#include "queued_context.h"

#include "materialsystem/deformations.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <emmintrin.h>
#include <type_traits>
#include <utility>

#include "materialsystem/imesh.h"
#include "materialsystem/imorph.h"
#include "mathlib/vmatrix.h"

#include "diag.h"
#include "draw_limits.h"
#include "matrix_layout.h"
#include "pixel_size.h"
#include "material.h"
#include "queued_mesh.h"
#include "var_block.h"

namespace g64ms {

namespace {

unsigned char colourByte(float channel) {
    return static_cast<unsigned char>(std::clamp(channel, 0.0f, 1.0f) * 255.0f + 0.5f);
}

Material* materialOf(IMaterial* material) {
    return static_cast<Material*>(static_cast<IMaterialInternal*>(material));
}

// ---- generic call recording: a call of RenderContext and the values of its arguments, in one payload

template <class... Parameters>
struct Packed;
template <>
struct Packed<> {};
template <class Head, class... Tail>
struct Packed<Head, Tail...> {
    Head head;
    Packed<Tail...> tail;
};

template <class Result, class... Parameters>
struct Call {
    Result (RenderContext::*function)(Parameters...);
    Packed<std::decay_t<Parameters>...> arguments;
};

inline void store(Packed<>&) {}
template <class Head, class... Tail, class Value, class... Values>
void store(Packed<Head, Tail...>& packed, Value&& value, Values&&... values) {
    // Copied as bytes: the packed types are plain data, and some of them (VMatrix) have no assignment operator to link.
    const Head converted = std::forward<Value>(value);
    std::memcpy(&packed.head, &converted, sizeof(Head));
    store(packed.tail, std::forward<Values>(values)...);
}

template <class Result, class... Parameters, class... Done>
void invoke(RenderContext& context, Result (RenderContext::*function)(Parameters...), const Packed<>&, const Done&... done) {
    (context.*function)(done...);
}
template <class Result, class... Parameters, class Head, class... Tail, class... Done>
void invoke(RenderContext& context, Result (RenderContext::*function)(Parameters...), const Packed<Head, Tail...>& packed, const Done&... done) {
    invoke(context, function, packed.tail, done..., packed.head);
}

template <class Result, class... Parameters>
void runCall(void* executor, const void* payload) {
    const auto* call = static_cast<const Call<Result, Parameters...>*>(payload);
    invoke(*static_cast<RenderContext*>(executor), call->function, call->arguments);
}

RenderContext& contextOf(void* executor) { return *static_cast<RenderContext*>(executor); }

// ---- the commands that need more than a call and its arguments

struct TextureRef {
    TextureServices* services;
    ITexture* texture;
};
void releaseTexture(void* object) {
    auto* ref = static_cast<TextureRef*>(object);
    ref->services->release(ref->texture);
}
void releaseMaterial(void* object) { static_cast<Material*>(object)->dropFromFrame(); }
void releaseBlock(void* object) { static_cast<VarBlock*>(object)->release(); }
void deleteMesh(void* object) { delete static_cast<QueuedMesh*>(object); }

struct BindCommand {
    Material* material;   // drawn with
    Material* bound;      // as the game bound it: a sub-rectangle, whose page is `material`
    VarBlock* block;
};
void runBind(void* executor, const void* payload) {
    const auto* command = static_cast<const BindCommand*>(payload);
    contextOf(executor).bindRecorded(*command->material, command->block->drawValues(), command->bound);
}

struct DynamicCommand {
    DynamicDraw draw;
    QueuedMesh* vertexOverride;   // when the override is one of ours: its twin is the shader API's mesh
    QueuedMesh* indexOverride;
};
void runDynamic(void* executor, const void* payload) {
    const auto* command = static_cast<const DynamicCommand*>(payload);
    DynamicDraw draw = command->draw;
    if (command->vertexOverride) draw.vertexOverride = command->vertexOverride->backing();
    if (command->indexOverride) draw.indexOverride = command->indexOverride->backing();
    contextOf(executor).drawDynamic(draw);
}

struct CreateStaticCommand {
    QueuedMesh* mesh;
    VertexFormat_t format;
    const char* group;
};
void runCreateStatic(void* executor, const void* payload) {
    const auto* command = static_cast<const CreateStaticCommand*>(payload);
    command->mesh->setBacking(contextOf(executor).createStaticMeshRecorded(command->format, command->group));
}

struct MeshCommand {
    QueuedMesh* mesh;
    int first;
    int count;
    int type;
};
void runDestroyStatic(void* executor, const void* payload) {
    QueuedMesh* mesh = static_cast<const MeshCommand*>(payload)->mesh;
    if (mesh->backing()) contextOf(executor).destroyStaticMeshRecorded(mesh->backing());
    mesh->setBacking(nullptr);
}
void runDrawStatic(void* executor, const void* payload) {
    const auto* command = static_cast<const MeshCommand*>(payload);
    if (command->mesh->backing()) command->mesh->backing()->Draw(command->first, command->count);
}
void runPrimitive(void* executor, const void* payload) {
    const auto* command = static_cast<const MeshCommand*>(payload);
    if (command->mesh->backing()) command->mesh->backing()->SetPrimitiveType(static_cast<MaterialPrimitiveType_t>(command->type));
}

struct SideMeshCommand {
    QueuedMesh* mesh;
    QueuedMesh* sideFront;   // the side mesh when it is one of ours
    IMesh* sideRaw;          // else the shader API's own
    int offset;
    bool flex;
};
void runSideMesh(void* executor, const void* payload) {
    const auto* command = static_cast<const SideMeshCommand*>(payload);
    IMesh* target = command->mesh->backing();
    if (!target) return;
    IMesh* side = command->sideFront ? command->sideFront->backing() : command->sideRaw;
    if (command->flex) {
        if (side) target->SetFlexMesh(side, command->offset);
        else target->DisableFlexMesh();
    } else {
        target->SetColorMesh(side, command->offset);
    }
}

// The flex mesh the game filled, written into the shader API's flex mesh and set on `mesh`.
struct FlexUploadCommand {
    QueuedMesh* mesh;
    QueuedMesh* flex;
    const uint8_t* vertices;
    int vertexCount;
    int vertexBytes;
    int offset;
};
void runFlexUpload(void* executor, const void* payload) {
    const auto* command = static_cast<const FlexUploadCommand*>(payload);
    IMesh* target = command->mesh->backing();
    IMesh* real = contextOf(executor).GetFlexMesh();
    if (!target || !real) return;
    MeshDesc_t desc;
    real->LockMesh(command->vertexCount, 0, desc);
    if (desc.m_pPosition && command->vertexCount > 0) std::memcpy(desc.m_pPosition, command->vertices, static_cast<size_t>(command->vertexCount) * command->vertexBytes);
    const int first = desc.m_nFirstVertex;
    real->UnlockMesh(command->vertexCount, 0, desc);
    command->flex->setBacking(real);
    target->SetFlexMesh(real, command->offset + first);
}

struct UploadCommand {
    QueuedMesh* mesh;
    const uint8_t* vertices;
    const uint16_t* indices;
    int firstVertex, vertexCount, firstIndex, indexCount, stride;
    bool modify;
};
// The start of the first locked vertex: the lowest address of any element of it. A mesh of colours alone has no position.
void* firstVertexOf(const VertexDesc_t& desc) {
    const void* elements[] = {desc.m_pPosition, desc.m_pBoneWeight, desc.m_pBoneMatrixIndex, desc.m_pNormal, desc.m_pColor, desc.m_pSpecular,
                              desc.m_pTexCoord[0], desc.m_pTexCoord[1], desc.m_pTexCoord[2], desc.m_pTexCoord[3],
                              desc.m_pTexCoord[4], desc.m_pTexCoord[5], desc.m_pTexCoord[6], desc.m_pTexCoord[7],
                              desc.m_pTangentS, desc.m_pTangentT, desc.m_pUserData};
    const void* first = nullptr;
    for (const void* element : elements) {
        if (element && (!first || element < first)) first = element;
    }
    return const_cast<void*>(first);
}

void runUpload(void* executor, const void* payload) {
    const auto* command = static_cast<const UploadCommand*>(payload);
    IMesh* mesh = command->mesh->backing();
    if (!mesh) return;
    MeshDesc_t desc;
    const bool whole = !command->modify && command->firstVertex == 0 && command->firstIndex == 0;
    if (whole) mesh->LockMesh(command->vertexCount, command->indexCount, desc);
    else mesh->ModifyBeginEx(false, command->firstVertex, command->vertexCount, command->firstIndex, command->indexCount, desc);
    if (void* vertex = firstVertexOf(desc); vertex && command->vertexCount > 0)
        std::memcpy(vertex, command->vertices, static_cast<size_t>(command->vertexCount) * command->stride);
    if (command->indexCount > 0 && desc.m_pIndices)
        std::memcpy(desc.m_pIndices, command->indices, static_cast<size_t>(command->indexCount) * sizeof(uint16_t));
    if (whole) mesh->UnlockMesh(command->vertexCount, command->indexCount, desc);
    else mesh->ModifyEnd(desc);
}

struct CopyCommand {
    ITexture* texture;
    int renderTargetId;
    bool hasSource, hasDestination;
    Rect_t source, destination;
};
void runCopyToTexture(void* executor, const void* payload) {
    const auto* command = static_cast<const CopyCommand*>(payload);
    Rect_t source = command->source, destination = command->destination;
    contextOf(executor).CopyRenderTargetToTextureEx(command->texture, command->renderTargetId, command->hasSource ? &source : nullptr,
                                                    command->hasDestination ? &destination : nullptr);
}
void runCopyToTarget(void* executor, const void* payload) {
    const auto* command = static_cast<const CopyCommand*>(payload);
    Rect_t source = command->source, destination = command->destination;
    contextOf(executor).CopyTextureToRenderTargetEx(command->renderTargetId, command->texture, command->hasSource ? &source : nullptr,
                                                    command->hasDestination ? &destination : nullptr);
}

struct StringCommand {
    unsigned long colour;
    const char* text;
};
void runBeginPix(void* executor, const void* payload) {
    const auto* command = static_cast<const StringCommand*>(payload);
    contextOf(executor).BeginPIXEvent(command->colour, command->text);
}
void runPixMarker(void* executor, const void* payload) {
    const auto* command = static_cast<const StringCommand*>(payload);
    contextOf(executor).SetPIXMarker(command->colour, command->text);
}
void runSyncToken(void* executor, const void* payload) { contextOf(executor).SyncToken(static_cast<const StringCommand*>(payload)->text); }

struct AmbientCubeCommand {
    float cube[6][4];
};
void runAmbientCube(void* executor, const void* payload) {
    const auto* command = static_cast<const AmbientCubeCommand*>(payload);
    Vector4D cube[6];
    for (int face = 0; face < 6; ++face) cube[face].Init(command->cube[face][0], command->cube[face][1], command->cube[face][2], command->cube[face][3]);
    contextOf(executor).SetAmbientLightCube(cube);
}

struct ClipPlaneCommand {
    float plane[4];
};
void runClipPlane(void* executor, const void* payload) { contextOf(executor).PushCustomClipPlane(static_cast<const ClipPlaneCommand*>(payload)->plane); }

struct FlexWeightsCommand {
    int first, count;
    const MorphWeight_t* weights;
};
void runFlexWeights(void* executor, const void* payload) {
    const auto* command = static_cast<const FlexWeightsCommand*>(payload);
    contextOf(executor).SetFlexWeights(command->first, command->count, command->weights);
}

struct AccumulateMorphCommand {
    IMorph* morph;
    int count;
    const MorphWeight_t* weights;
};
void runAccumulateMorph(void* executor, const void* payload) {
    const auto* command = static_cast<const AccumulateMorphCommand*>(payload);
    contextOf(executor).AccumulateMorph(command->morph, command->count, command->weights);
}

struct DeformationCommand {
    alignas(BoxDeformation_t) uint8_t bytes[sizeof(BoxDeformation_t)];
};
void runPushDeformation(void* executor, const void* payload) {
    contextOf(executor).PushDeformation(reinterpret_cast<const DeformationBase_t*>(static_cast<const DeformationCommand*>(payload)->bytes));
}

template <class Work>
void runService(void* executor, void* argument) {
    (*static_cast<Work*>(argument))(contextOf(executor));
}

}   // namespace

// ---- construction, recording helpers

QueuedRenderContext::QueuedRenderContext(const QueuedContextParts& parts)
    : queue_(parts.queue),
      executor_(parts.executor),
      textures_(parts.textures),
      queries_(parts.queries),
      toneMapping_(parts.toneMapping),
      targets_(parts.textures, parts.backBufferWidth, parts.backBufferHeight),
      backWidth_(parts.backBufferWidth),
      backHeight_(parts.backBufferHeight),
      dynamicMesh_(std::make_unique<QueuedMesh>(*this, 0, true)),
      renderData_(parts.queue.maxLead()) {}

QueuedRenderContext::~QueuedRenderContext() {
    queue_.drain();
    if (boundBlock_) boundBlock_->release();
    for (QueuedMesh* mesh : staticMeshes_) delete mesh;
}

void QueuedRenderContext::endFrame() {
    // While the model that left it still holds the material. Without one owed the bound material may be gone by now: nothing holds it
    // once the frame that bound it has been drawn.
    if (bindOwed_) settleBind();
    frameStartDepthClears_ = sceneDepthClears_;
    queue_.endFrame();
    renderData_.nextFrame();
}
void QueuedRenderContext::recordBeginFrame() { record(&RenderContext::beginFrame); }
void QueuedRenderContext::recordEndFrame() { record(&RenderContext::endFrame); }
void QueuedRenderContext::recordPresent() { record(&RenderContext::present); }

void QueuedRenderContext::unsupported(const char* name) {
    if (!unsupportedSeen_.insert(name).second) return;
    unsupportedNames_.push_back(name);
    Warn("QueuedRenderContext: %s is not available yet\n", name);
}

template <class Result, class... Parameters, class... Arguments>
void QueuedRenderContext::record(Result (RenderContext::*function)(Parameters...), Arguments&&... arguments) {
    auto* call = queue_.recording().append<Call<Result, Parameters...>>(&runCall<Result, Parameters...>);
    call->function = function;
    store(call->arguments, std::forward<Arguments>(arguments)...);
}

// A call that only changes the executing context's draw state: a parallel draw run may run it (frame_buffer.h).
template <class Result, class... Parameters, class... Arguments>
void QueuedRenderContext::recordState(Result (RenderContext::*function)(Parameters...), Arguments&&... arguments) {
    auto* call = queue_.recording().append<Call<Result, Parameters...>>(&runCall<Result, Parameters...>, CommandKind::State);
    call->function = function;
    store(call->arguments, std::forward<Arguments>(arguments)...);
}

template <class Work>
void QueuedRenderContext::sync(Work&& work) {
    using Stored = std::remove_reference_t<Work>;
    queue_.runSync(&runService<Stored>, &work);
}

void QueuedRenderContext::keepTexture(ITexture* texture) {
    if (!texture) return;
    const uint64_t serial = queue_.bufferSerial();
    if (serial == lastKeptSerial_ && texture == lastKeptTexture_) return;
    textures_.retain(texture);
    auto* reference = static_cast<TextureRef*>(queue_.recording().allocateData(sizeof(TextureRef)));
    *reference = {&textures_, texture};
    queue_.recording().retain(reference, &releaseTexture);
    lastKeptSerial_ = serial;
    lastKeptTexture_ = texture;
}

const char* QueuedRenderContext::copyString(const char* text) {
    if (!text) text = "";
    const size_t bytes = std::strlen(text) + 1;
    char* copy = static_cast<char*>(queue_.recording().allocateData(bytes));
    std::memcpy(copy, text, bytes);
    return copy;
}

// ---- frame and flush

void QueuedRenderContext::BeginRender() { ++renderDepth_; }
void QueuedRenderContext::EndRender() { --renderDepth_; }
void QueuedRenderContext::SyncToken(const char* token) {
    queue_.recording().append<StringCommand>(&runSyncToken)->text = copyString(token);
}
void QueuedRenderContext::BeginPIXEvent(unsigned long color, const char* name) {
    auto* command = queue_.recording().append<StringCommand>(&runBeginPix);
    command->colour = color;
    command->text = copyString(name);
}
void QueuedRenderContext::EndPIXEvent() { record(&RenderContext::EndPIXEvent); }
void QueuedRenderContext::SetPIXMarker(unsigned long color, const char* name) {
    auto* command = queue_.recording().append<StringCommand>(&runPixMarker);
    command->colour = color;
    command->text = copyString(name);
}

// ---- binding

Material* QueuedRenderContext::readyMaterial(Material& material) {
    material.requestLoad(G64_LOAD);
    // A material from CreateMaterial is often drawn once, into a render target in the frame that made it, and stock draws it:
    // its load (only the shader's initialisation: the .vmt came parsed) is finished here instead of standing in.
    // Nor does it stand in for one with proxies: stock calls them at every bind, the first included, and they may be Lua.
    if (material.loadPending() && (material.IsManuallyCreated() || material.pendingHasProxies())) material.awaitLoad();
    if (material.loadPending() || material.loadFailed()) return nullptr;   // a failed file stays failed: no render-thread sync each bind
    // A sub-rectangle draws with its page (stock's forwards every drawing call to it): the page is what is loaded and captured.
    if (Material* page = material.subRectPage()) return readyMaterial(*page);
    // Without a load job (a synchronous dictionary, or a material uncached since its job) the render thread initialises the material
    // before the variables are copied below, so that they are the ones its shader made.
    if (!material.shaderReady()) {
        sync([&material](RenderContext&) { material.Precache(); });
        if (material.loadFailed()) return nullptr;
    }
    return &material;
}

bool QueuedRenderContext::prepareBind(Material& asked, void* proxyData, PreparedBind* prepared, bool tinted, bool runsProxies) {
    Material* ready = readyMaterial(asked);
    if (!ready) return false;
    Material& material = *ready;
    // Proxies are made and run here, on the game thread, before the variables are copied for this draw.
    material.ensureProxies();
    if (runsProxies && material.HasProxy()) material.CallBindProxy(proxyData);

    VarBlock* block = material.publishedVars();
    // The colour a model draw left in the material shows in this draw: only now is it a change to the block and the shader's caches.
    if (block && !tinted && material.tintUnpublished()) material.reportTint();
    const uint32_t changeId = material.GetChangeID();
    if (!block || material.publishedChangeId() != changeId) {
        block = VarBlock::capture(material, textures_);
        material.publishVars(block, changeId);
        if (block->askBindings()) {
            FrameBuffer& buffer = queue_.recording();
            block->addRef();
            buffer.retain(block, &releaseBlock);
            buffer.prepareFirst([](void*, void* object) { static_cast<VarBlock*>(object)->makeBindings(); }, block);
        }
    }
    prepared->material = &material;
    prepared->block = block;
    return true;
}

void QueuedRenderContext::keepMaterial(Material& material) {
    const uint64_t serial = queue_.bufferSerial();
    if (material.lastQueuedFrame() == serial) return;
    material.keepForFrame();
    queue_.recording().retain(&material, &releaseMaterial);
    material.setLastQueuedFrame(serial);
}

// The render thread draws with the bound material and reports the one the game named from GetCurrentMaterial: both live until it has.
void QueuedRenderContext::keepBound() {
    keepMaterial(*boundDrawn_);
    keepMaterial(*currentMaterial_);
    boundBuffer_ = queue_.bufferSerial();
    if (boundBlock_->lastBuffer == boundBuffer_) return;
    boundBlock_->addRef();
    queue_.recording().retain(boundBlock_, &releaseBlock);
    boundBlock_->lastBuffer = boundBuffer_;
}

void QueuedRenderContext::settleBind() {
    if (bindOwed_) {
        bindMaterial(*currentMaterial_, nullptr, false);
    } else if (!currentHidden_ && boundDrawn_) {
        if (boundDrawn_->renderStateSerial() != boundState_) bindMaterial(*currentMaterial_, lastProxyData_, false);
        else if (boundBuffer_ != queue_.bufferSerial()) keepBound();
    }
}

void QueuedRenderContext::forgetMaterial(const Material& material) {
    if (currentMaterial_ != &material && boundDrawn_ != &material) return;
    boundDrawn_ = nullptr;
    bindOwed_ = false;
    lastProxyData_ = nullptr;
    if (Material* hidden = executor_.hiddenMaterial(); hidden && hidden != &material) {
        bindStandIn(*hidden);
    } else {
        currentMaterial_ = nullptr;
        currentHidden_ = true;
    }
}

void QueuedRenderContext::boundByModel(Material& material) {
    keepMaterial(material);
    currentMaterial_ = &material;
    currentHidden_ = false;
    bindOwed_ = true;
}

void QueuedRenderContext::bindMaterial(Material& material, void* proxyData, bool runsProxies) {
    lastProxyData_ = proxyData;
    bindOwed_ = false;
    PreparedBind prepared;
    if (!prepareBind(material, proxyData, &prepared, false, runsProxies)) {
        bindStandIn(material);
        return;
    }
    currentHidden_ = false;
    VarBlock* block = prepared.block;

    Material& drawn = *prepared.material;
    block->addRef();
    if (boundBlock_) boundBlock_->release();
    boundBlock_ = block;
    currentMaterial_ = &material;
    boundDrawn_ = &drawn;
    boundState_ = drawn.renderStateSerial();
    keepBound();
    auto* command = queue_.recording().append<BindCommand>(&runBind, CommandKind::State);
    command->material = &drawn;
    command->bound = &material;
    command->block = block;
}

// The material is still loading: draws are skipped until a bind finds it ready (docs/materialsystem-rewrite.md section 16.3).
// The game still sees it as the bound material, and its proxies do not run for this bind.
void QueuedRenderContext::bindStandIn(Material& material) {
    currentMaterial_ = &material;
    currentHidden_ = true;
    recordState(&RenderContext::bindHidden);
}

void QueuedRenderContext::Bind(IMaterial* material, void* proxyData) {
    if (material) bindMaterial(*materialOf(material), proxyData);
}

void QueuedRenderContext::BindLocalCubemap(ITexture* texture) {
    texture = boundCubemap(textures_, texture);
    localCubemap_ = texture;
    keepTexture(texture);
    if (texture && textures_.askBinding(texture)) {
        FrameBuffer& buffer = queue_.recording();
        auto* reference = static_cast<TextureRef*>(buffer.allocateData(sizeof(TextureRef)));
        *reference = {&textures_, texture};
        buffer.prepareFirst([](void*, void* object) {
            const auto* named = static_cast<const TextureRef*>(object);
            named->services->makeBindings(named->texture);
        }, reference);
    }
    recordState(&RenderContext::BindLocalCubemap, texture);
}
ITexture* QueuedRenderContext::GetLocalCubemap() { return localCubemap_ ? localCubemap_ : MaterialVar::StartingCubemap(); }
void QueuedRenderContext::BindLightmapTexture(ITexture*) { unsupported("BindLightmapTexture"); }
IMaterial* QueuedRenderContext::GetCurrentMaterial() { return currentMaterial_; }
int QueuedRenderContext::GetCurrentNumBones() const { return numBones_; }
void* QueuedRenderContext::GetCurrentProxy() { return lastProxyData_; }
void QueuedRenderContext::SetNumBoneWeights(int numBones) {
    numBones_ = numBones;
    recordState(&RenderContext::SetNumBoneWeights, numBones);
}
void QueuedRenderContext::LoadBoneMatrix(int boneIndex, const matrix3x4_t& matrix) { recordState(&RenderContext::LoadBoneMatrix, boneIndex, matrix); }
// Answered here, on the game thread: the comparison reads only what a precached material keeps (render_context.cpp).
int QueuedRenderContext::CompareMaterialCombos(IMaterial* material1, IMaterial* material2, int lightMapID1, int lightMapID2) {
    return executor_.CompareMaterialCombos(material1, material2, lightMapID1, lightMapID2);
}

// ---- render targets and viewport

void QueuedRenderContext::SetRenderTarget(ITexture* texture) { SetRenderTargetEx(0, texture); }
void QueuedRenderContext::SetRenderTargetEx(int renderTargetId, ITexture* texture) {
    targets_.setTarget(renderTargetId, texture);
    keepTexture(texture);
    record(&RenderContext::SetRenderTargetEx, renderTargetId, texture);
}
ITexture* QueuedRenderContext::GetRenderTarget() { return targets_.top().colour[0]; }
void QueuedRenderContext::GetRenderTargetDimensions(int& width, int& height) const { targets_.sizeOf(targets_.top().colour[0], width, height); }
void QueuedRenderContext::GetWindowSize(int& width, int& height) const {
    width = backWidth_;
    height = backHeight_;
}
void QueuedRenderContext::Viewport(int x, int y, int width, int height) {
    targets_.setViewport(x, y, width, height);
    record(&RenderContext::Viewport, x, y, width, height);
}
void QueuedRenderContext::countDepthClear(bool depth) {
    const RenderTargetStack::Level& level = targets_.top();
    if (!depth || level.depth) return;
    if (!level.colour[0]) {
        sceneDepthClears_++;
        return;
    }
    int width, height;
    targets_.sizeOf(level.colour[0], width, height);
    if (width == backWidth_ && height == backHeight_) targetDepthClears_++;
}
bool QueuedRenderContext::recordsSceneView() const {
    const RenderTargetStack::Level& level = targets_.top();
    if (level.colour[0] || level.depth || !fullDepthRange_ || stencilEnabled_) return false;
    if (customClipPlanes_ > 0 || heightClipMode_ != MATERIAL_HEIGHTCLIPMODE_DISABLE) return false;
    if (level.viewport[0] != 0 || level.viewport[1] != 0 || level.viewport[2] != backWidth_ || level.viewport[3] != backHeight_) return false;
    const sa12::M4& projection = transforms_.Top(sa12::Transforms::Projection);
    // Perspective (w is the distance in front of the camera), and depth from z and w alone: an oblique near plane makes x and y
    // feed depth, and the renderer's conversion of depth back to distance would be wrong.
    return projection.m[2][3] != 0.0f && projection.m[3][3] == 0.0f && projection.m[0][2] == 0.0f && projection.m[1][2] == 0.0f;
}
void QueuedRenderContext::GetViewport(int& x, int& y, int& width, int& height) const {
    const int* viewport = targets_.top().viewport;
    x = viewport[0];
    y = viewport[1];
    width = viewport[2];
    height = viewport[3];
}
void QueuedRenderContext::PushRenderTargetAndViewport() {
    targets_.push();
    record(static_cast<void (RenderContext::*)()>(&RenderContext::PushRenderTargetAndViewport));
}
void QueuedRenderContext::PushRenderTargetAndViewport(ITexture* texture) {
    targets_.push(texture);
    keepTexture(texture);
    record(static_cast<void (RenderContext::*)(ITexture*)>(&RenderContext::PushRenderTargetAndViewport), texture);
}
void QueuedRenderContext::PushRenderTargetAndViewport(ITexture* texture, int viewX, int viewY, int viewWidth, int viewHeight) {
    targets_.push(texture, nullptr, viewX, viewY, viewWidth, viewHeight);
    keepTexture(texture);
    record(static_cast<void (RenderContext::*)(ITexture*, int, int, int, int)>(&RenderContext::PushRenderTargetAndViewport), texture, viewX, viewY,
           viewWidth, viewHeight);
}
void QueuedRenderContext::PushRenderTargetAndViewport(ITexture* texture, ITexture* depthTexture, int viewX, int viewY, int viewWidth, int viewHeight) {
    targets_.push(texture, depthTexture, viewX, viewY, viewWidth, viewHeight);
    keepTexture(texture);
    keepTexture(depthTexture);
    record(static_cast<void (RenderContext::*)(ITexture*, ITexture*, int, int, int, int)>(&RenderContext::PushRenderTargetAndViewport), texture,
           depthTexture, viewX, viewY, viewWidth, viewHeight);
}
void QueuedRenderContext::PopRenderTargetAndViewport() {
    if (targets_.pop()) record(&RenderContext::PopRenderTargetAndViewport);
}
void QueuedRenderContext::CopyRenderTargetToTexture(ITexture* texture) {
    keepTexture(texture);
    record(&RenderContext::CopyRenderTargetToTexture, texture);
}

void QueuedRenderContext::CopyRenderTargetToTextureEx(ITexture* texture, int renderTargetId, Rect_t* sourceRect, Rect_t* destinationRect) {
    keepTexture(texture);
    auto* command = queue_.recording().append<CopyCommand>(&runCopyToTexture);
    *command = {texture, renderTargetId, sourceRect != nullptr, destinationRect != nullptr, sourceRect ? *sourceRect : Rect_t(), destinationRect ? *destinationRect : Rect_t()};
}
void QueuedRenderContext::CopyTextureToRenderTargetEx(int renderTargetId, ITexture* texture, Rect_t* sourceRect, Rect_t* destinationRect) {
    keepTexture(texture);
    auto* command = queue_.recording().append<CopyCommand>(&runCopyToTarget);
    *command = {texture, renderTargetId, sourceRect != nullptr, destinationRect != nullptr, sourceRect ? *sourceRect : Rect_t(), destinationRect ? *destinationRect : Rect_t()};
}
void QueuedRenderContext::SetFrameBufferCopyTexture(ITexture* texture, int textureIndex) {
    if (textureIndex >= 0 && textureIndex < kFrameBufferCopies) frameBufferCopies_[textureIndex] = texture;
    keepTexture(texture);
    record(&RenderContext::SetFrameBufferCopyTexture, texture, textureIndex);
}
ITexture* QueuedRenderContext::GetFrameBufferCopyTexture(int textureIndex) {
    return textureIndex >= 0 && textureIndex < kFrameBufferCopies ? frameBufferCopies_[textureIndex] : nullptr;
}
void QueuedRenderContext::ReadPixels(int x, int y, int width, int height, unsigned char* data, ImageFormat dstFormat) {
    sync([=](RenderContext& context) { context.ReadPixels(x, y, width, height, data, dstFormat); });
}
void QueuedRenderContext::ReadPixelsAndStretch(Rect_t* srcRect, Rect_t* dstRect, unsigned char* buffer, ImageFormat dstFormat, int dstStride) {
    sync([=](RenderContext& context) { context.ReadPixelsAndStretch(srcRect, dstRect, buffer, dstFormat, dstStride); });
}

// ---- clears, clipping, fog and the state the game reads back


void QueuedRenderContext::Flush(bool flushHardware) { record(&RenderContext::Flush, flushHardware); }
void QueuedRenderContext::BindLightmapPage(int lightmapPageID) { recordState(&RenderContext::BindLightmapPage, lightmapPageID); }
void QueuedRenderContext::DepthRange(float zNear, float zFar) {
    fullDepthRange_ = zNear == 0.0f && zFar == 1.0f;
    record(&RenderContext::DepthRange, zNear, zFar);
}
void QueuedRenderContext::ClearBuffers(bool bClearColor, bool bClearDepth, bool bClearStencil) {
    countDepthClear(bClearDepth);
    record(&RenderContext::ClearBuffers, bClearColor, bClearDepth, bClearStencil);
}
void QueuedRenderContext::SetAmbientLight(float r, float g, float b) { recordState(&RenderContext::SetAmbientLight, r, g, b); }
void QueuedRenderContext::SetLight(int lightNum, const LightDesc_t& desc) { recordState(&RenderContext::SetLight, lightNum, desc); }
void QueuedRenderContext::CullMode(MaterialCullMode_t cullMode) {
    cullMode_ = cullMode;
    recordState(&RenderContext::CullMode, cullMode);
}
void QueuedRenderContext::SetHeightClipZ(float z) { recordState(&RenderContext::SetHeightClipZ, z); }
void QueuedRenderContext::ClearSelectionNames() { record(&RenderContext::ClearSelectionNames); }
void QueuedRenderContext::LoadSelectionName(int name) { record(&RenderContext::LoadSelectionName, name); }
void QueuedRenderContext::PushSelectionName(int name) { record(&RenderContext::PushSelectionName, name); }
void QueuedRenderContext::PopSelectionName() { record(&RenderContext::PopSelectionName); }
void QueuedRenderContext::ClearColor3ub(unsigned char r, unsigned char g, unsigned char b) { record(&RenderContext::ClearColor3ub, r, g, b); }
void QueuedRenderContext::ClearColor4ub(unsigned char r, unsigned char g, unsigned char b, unsigned char a) { record(&RenderContext::ClearColor4ub, r, g, b, a); }
void QueuedRenderContext::OverrideDepthEnable(bool bEnable, bool bDepthEnable) {
    depthOverridden_ = bEnable;
    recordState(&RenderContext::OverrideDepthEnable, bEnable, bDepthEnable);
}
void QueuedRenderContext::DestroyOcclusionQueryObject(OcclusionQueryObjectHandle_t query) { record(&RenderContext::DestroyOcclusionQueryObject, query); }
void QueuedRenderContext::BeginOcclusionQueryDrawing(OcclusionQueryObjectHandle_t query) { record(&RenderContext::BeginOcclusionQueryDrawing, query); }
void QueuedRenderContext::EndOcclusionQueryDrawing(OcclusionQueryObjectHandle_t query) { record(&RenderContext::EndOcclusionQueryDrawing, query); }
void QueuedRenderContext::EnableUserClipTransformOverride(bool bEnable) { recordState(&RenderContext::EnableUserClipTransformOverride, bEnable); }
void QueuedRenderContext::UserClipTransform(const ::VMatrix &worldToView) { recordState(&RenderContext::UserClipTransform, worldToView); }
void QueuedRenderContext::SetFloatRenderingParameter(int parm_number, float value) { recordState(&RenderContext::SetFloatRenderingParameter, parm_number, value); }
void QueuedRenderContext::SetIntRenderingParameter(int parm_number, int value) { recordState(&RenderContext::SetIntRenderingParameter, parm_number, value); }
void QueuedRenderContext::SetVectorRenderingParameter(int parm_number, Vector const &value) { recordState(&RenderContext::SetVectorRenderingParameter, parm_number, value); }
void QueuedRenderContext::SetStencilEnable(bool onoff) {
    stencilEnabled_ = onoff;
    recordState(&RenderContext::SetStencilEnable, onoff);
}
void QueuedRenderContext::SetStencilFailOperation(StencilOperation_t op) { recordState(&RenderContext::SetStencilFailOperation, op); }
void QueuedRenderContext::SetStencilZFailOperation(StencilOperation_t op) { recordState(&RenderContext::SetStencilZFailOperation, op); }
void QueuedRenderContext::SetStencilPassOperation(StencilOperation_t op) { recordState(&RenderContext::SetStencilPassOperation, op); }
void QueuedRenderContext::SetStencilCompareFunction(StencilComparisonFunction_t cmpfn) { recordState(&RenderContext::SetStencilCompareFunction, cmpfn); }
void QueuedRenderContext::SetStencilReferenceValue(int ref) { recordState(&RenderContext::SetStencilReferenceValue, ref); }
void QueuedRenderContext::SetStencilTestMask(uint32 msk) { recordState(&RenderContext::SetStencilTestMask, msk); }
void QueuedRenderContext::SetStencilWriteMask(uint32 msk) { recordState(&RenderContext::SetStencilWriteMask, msk); }
void QueuedRenderContext::ClearStencilBufferRectangle(int xmin, int ymin, int xmax, int ymax,int value) { record(&RenderContext::ClearStencilBufferRectangle, xmin, ymin, xmax, ymax, value); }
void QueuedRenderContext::PopCustomClipPlane() {
    if (customClipPlanes_ > 0) customClipPlanes_--;
    recordState(&RenderContext::PopCustomClipPlane);
}
void QueuedRenderContext::DisableAllLocalLights() { recordState(&RenderContext::DisableAllLocalLights); }
void QueuedRenderContext::ClearBuffersObeyStencil(bool bClearColor, bool bClearDepth) {
    countDepthClear(bClearDepth);
    record(&RenderContext::ClearBuffersObeyStencil, bClearColor, bClearDepth);
}
void QueuedRenderContext::SetShadowDepthBiasFactors(float fSlopeScaleDepthBias, float fDepthBias) { recordState(&RenderContext::SetShadowDepthBiasFactors, fSlopeScaleDepthBias, fDepthBias); }
void QueuedRenderContext::PerformFullScreenStencilOperation() { record(&RenderContext::PerformFullScreenStencilOperation); }
void QueuedRenderContext::SetLightingOrigin(Vector vLightingOrigin) { recordState(&RenderContext::SetLightingOrigin, vLightingOrigin); }
void QueuedRenderContext::SetScissorRect(const int nLeft, const int nTop, const int nRight, const int nBottom, const bool bEnableScissor) {
    scissorEnabled_ = bEnableScissor;
    // The shader API reads the rectangle at each draw, as its other state. What was put off until the next serial command sets its own.
    recordState(&RenderContext::SetScissorRect, nLeft, nTop, nRight, nBottom, bEnableScissor);
}
void QueuedRenderContext::OverrideAlphaWriteEnable(bool bEnable, bool bAlphaWriteEnable) { recordState(&RenderContext::OverrideAlphaWriteEnable, bEnable, bAlphaWriteEnable); }
void QueuedRenderContext::OverrideColorWriteEnable(bool bOverrideEnable, bool bColorWriteEnable) { recordState(&RenderContext::OverrideColorWriteEnable, bOverrideEnable, bColorWriteEnable); }
void QueuedRenderContext::ClearBuffersObeyStencilEx(bool bClearColor, bool bClearAlpha, bool bClearDepth) {
    countDepthClear(bClearDepth);
    record(&RenderContext::ClearBuffersObeyStencilEx, bClearColor, bClearAlpha, bClearDepth);
}
void QueuedRenderContext::OverrideTextureFilter(bool minFilter, int filter) { recordState(&RenderContext::OverrideTextureFilter, minFilter, filter); }
void QueuedRenderContext::OverrideBlend(bool enable, bool separate, int source, int destination, int operation) { recordState(&RenderContext::OverrideBlend, enable, separate, source, destination, operation); }
void QueuedRenderContext::OverrideBlendAlpha(bool enable, bool separate, int source, int destination, int operation) { recordState(&RenderContext::OverrideBlendAlpha, enable, separate, source, destination, operation); }

// Stock 0x36DB0: returns the state before the call.
bool QueuedRenderContext::EnableClipping(bool enable) {
    if (enable == clippingEnabled_) return enable;
    clippingEnabled_ = enable;
    recordState(&RenderContext::EnableClipping, enable);
    return !enable;
}
void QueuedRenderContext::SetHeightClipMode(MaterialHeightClipMode_t mode) {
    heightClipMode_ = mode;
    recordState(&RenderContext::SetHeightClipMode, mode);
}
MaterialHeightClipMode_t QueuedRenderContext::GetHeightClipMode() { return static_cast<MaterialHeightClipMode_t>(heightClipMode_); }
void QueuedRenderContext::PushCustomClipPlane(const float* plane) {
    customClipPlanes_++;
    auto* command = queue_.recording().append<ClipPlaneCommand>(&runClipPlane, CommandKind::State);
    std::memcpy(command->plane, plane, sizeof(command->plane));
}

void QueuedRenderContext::FogMode(MaterialFogMode_t mode) {
    fogMode_ = mode;
    recordState(&RenderContext::FogMode, mode);
}
MaterialFogMode_t QueuedRenderContext::GetFogMode() { return fogMode_; }
void QueuedRenderContext::FogStart(float start) {
    fogStart_ = start;
    recordState(&RenderContext::FogStart, start);
}
void QueuedRenderContext::FogEnd(float end) {
    fogEnd_ = end;
    recordState(&RenderContext::FogEnd, end);
}
void QueuedRenderContext::SetFogZ(float fogZ) {
    fogZ_ = fogZ;
    recordState(&RenderContext::SetFogZ, fogZ);
}
void QueuedRenderContext::FogColor3ub(unsigned char r, unsigned char g, unsigned char b) {
    fogColour_[0] = r;
    fogColour_[1] = g;
    fogColour_[2] = b;
    recordState(&RenderContext::FogColor3ub, r, g, b);
}
void QueuedRenderContext::FogColor3f(float r, float g, float b) { FogColor3ub(colourByte(r), colourByte(g), colourByte(b)); }
void QueuedRenderContext::FogColor3fv(const float* rgb) { FogColor3f(rgb[0], rgb[1], rgb[2]); }
void QueuedRenderContext::FogColor3ubv(const unsigned char* rgb) { FogColor3ub(rgb[0], rgb[1], rgb[2]); }
void QueuedRenderContext::GetFogColor(unsigned char* rgb) { std::memcpy(rgb, fogColour_, sizeof(fogColour_)); }
void QueuedRenderContext::GetFogDistances(float* start, float* end, float* fogZ) {
    if (start) *start = fogStart_;
    if (end) *end = fogEnd_;
    if (fogZ) *fogZ = fogZ_;
}
void QueuedRenderContext::FogMaxDensity(float maxDensity) {
    fogMaxDensity_ = maxDensity;
    recordState(&RenderContext::FogMaxDensity, maxDensity);
}
float QueuedRenderContext::GetFogMaxDensity() { return fogMaxDensity_; }

// ---- matrices: the game thread keeps the stacks too, so that GetMatrix and the camera position answer at once

void QueuedRenderContext::MatrixMode(MaterialMatrixMode_t mode) {
    transforms_.SetMode(static_cast<int>(mode));
    recordState(&RenderContext::MatrixMode, mode);
}
void QueuedRenderContext::PushMatrix() {
    transforms_.Push();
    recordState(&RenderContext::PushMatrix);
}
void QueuedRenderContext::PopMatrix() {
    transforms_.Pop();
    modelMatrixSet();
    recordState(&RenderContext::PopMatrix);
}
void QueuedRenderContext::LoadIdentity() {
    transforms_.LoadIdentity();
    recordState(&RenderContext::LoadIdentity);
}
// transforms_ is the render thread's shader API stack as it will be, in Direct3D's layout: the game's VMatrix transposed
// (RenderContext::LoadMatrix).
static sa12::M4 apiMatrix(const ::VMatrix& matrix) {
    sa12::M4 m;
    transposeMatrix(matrix.Base(), m.F());
    return m;
}
void QueuedRenderContext::LoadMatrix(const ::VMatrix& matrix) {
    transforms_.Load(apiMatrix(matrix).F());
    modelMatrixSet();
    recordState(static_cast<void (RenderContext::*)(const ::VMatrix&)>(&RenderContext::LoadMatrix), matrix);
}
void QueuedRenderContext::LoadMatrix(const matrix3x4_t& matrix) {
    transforms_.Load(apiMatrix(::VMatrix(matrix)).F());
    modelMatrixSet();
    recordState(static_cast<void (RenderContext::*)(const matrix3x4_t&)>(&RenderContext::LoadMatrix), matrix);
}
void QueuedRenderContext::MultMatrix(const ::VMatrix& matrix) {
    transforms_.Mult(apiMatrix(matrix));
    modelMatrixSet();
    recordState(static_cast<void (RenderContext::*)(const ::VMatrix&)>(&RenderContext::MultMatrix), matrix);
}
void QueuedRenderContext::MultMatrix(const matrix3x4_t& matrix) {
    transforms_.Mult(apiMatrix(::VMatrix(matrix)));
    modelMatrixSet();
    recordState(static_cast<void (RenderContext::*)(const matrix3x4_t&)>(&RenderContext::MultMatrix), matrix);
}
void QueuedRenderContext::MultMatrixLocal(const ::VMatrix& matrix) {
    transforms_.MultLocal(apiMatrix(matrix));
    modelMatrixSet();
    recordState(static_cast<void (RenderContext::*)(const ::VMatrix&)>(&RenderContext::MultMatrixLocal), matrix);
}
void QueuedRenderContext::MultMatrixLocal(const matrix3x4_t& matrix) {
    transforms_.MultLocal(apiMatrix(::VMatrix(matrix)));
    modelMatrixSet();
    recordState(static_cast<void (RenderContext::*)(const matrix3x4_t&)>(&RenderContext::MultMatrixLocal), matrix);
}
void QueuedRenderContext::modelMatrixSet() {
    if (!worldEndHook_ || transforms_.mode != sa12::Transforms::Model) return;
    if (!modelMatrixIsIdentity()) worldEndHook_(worldHookUser_, *this);
}
bool QueuedRenderContext::modelMatrixIsIdentity() const {
    const sa12::M4 identity = sa12::M4::Identity();
    return std::memcmp(transforms_.Top(sa12::Transforms::Model).F(), identity.F(), sizeof(float) * 16) == 0;
}
void QueuedRenderContext::GetMatrix(MaterialMatrixMode_t mode, ::VMatrix* matrix) {
    const int index = static_cast<int>(mode) < sa12::Transforms::Modes ? static_cast<int>(mode) : sa12::Transforms::Model;
    transposeMatrix(transforms_.Top(index).F(), matrix->Base());
}
void QueuedRenderContext::GetMatrix(MaterialMatrixMode_t mode, matrix3x4_t* matrix) {
    ::VMatrix full;
    GetMatrix(mode, &full);
    std::copy_n(full.Base(), 12, matrix->Base());
}
void QueuedRenderContext::Ortho(double left, double top, double right, double bottom, double zNear, double zFar) {
    transforms_.Ortho(left, top, right, bottom, zNear, zFar);
    recordState(&RenderContext::Ortho, left, top, right, bottom, zNear, zFar);
}
void QueuedRenderContext::PerspectiveX(double fovx, double aspect, double zNear, double zFar) {
    transforms_.PerspectiveX(fovx, aspect, zNear, zFar);
    recordState(&RenderContext::PerspectiveX, fovx, aspect, zNear, zFar);
}
void QueuedRenderContext::PerspectiveOffCenterX(double fovx, double aspect, double zNear, double zFar, double bottom, double top, double left, double right) {
    transforms_.PerspectiveOffCenterX(fovx, aspect, zNear, zFar, bottom, top, left, right);
    recordState(&RenderContext::PerspectiveOffCenterX, fovx, aspect, zNear, zFar, bottom, top, left, right);
}
void QueuedRenderContext::PickMatrix(int x, int y, int width, int height) { recordState(&RenderContext::PickMatrix, x, y, width, height); }
void QueuedRenderContext::Rotate(float angle, float x, float y, float z) {
    transforms_.Rotate(angle, x, y, z);
    modelMatrixSet();
    recordState(&RenderContext::Rotate, angle, x, y, z);
}
void QueuedRenderContext::Translate(float x, float y, float z) {
    transforms_.Translate(x, y, z);
    modelMatrixSet();
    recordState(&RenderContext::Translate, x, y, z);
}
void QueuedRenderContext::Scale(float x, float y, float z) {
    transforms_.Scale(x, y, z);
    modelMatrixSet();
    recordState(&RenderContext::Scale, x, y, z);
}
void QueuedRenderContext::GetWorldSpaceCameraPosition(Vector* position) { std::memcpy(&position->x, transforms_.camera, 12); }
void QueuedRenderContext::GetWorldSpaceCameraVectors(Vector*, Vector*, Vector*) { unsupported("GetWorldSpaceCameraVectors"); }
float QueuedRenderContext::ComputePixelWidthOfSphere(const Vector& origin, float radius) { return ComputePixelDiameterOfSphere(origin, radius) * 2.0f; }
float QueuedRenderContext::ComputePixelDiameterOfSphere(const Vector& origin, float radius) {
    ::VMatrix view, projection;
    GetMatrix(MATERIAL_VIEW, &view);
    GetMatrix(MATERIAL_PROJECTION, &projection);
    int x, y, width, height;
    GetViewport(x, y, width, height);
    return pixelDiameterOfSphere(view, projection, height, origin, radius);
}

// ---- lights, flashlight, tone mapping

void QueuedRenderContext::SetAmbientLightCube(Vector4D cube[6]) {
    auto* command = queue_.recording().append<AmbientCubeCommand>(&runAmbientCube, CommandKind::State);
    for (int face = 0; face < 6; ++face) std::copy_n(cube[face].Base(), 4, command->cube[face]);
}
void QueuedRenderContext::SetFlashlightMode(bool enable) {
    flashlightMode_ = enable;
    recordState(&RenderContext::SetFlashlightMode, enable);
}
bool QueuedRenderContext::GetFlashlightMode() const { return flashlightMode_; }
// The state is GMod's 0x98 bytes (GModFlashlightState), copied whole: the SDK type is 0x88, and the shader API reads all of it.
void QueuedRenderContext::SetFlashlightState(const FlashlightState_t& state, const ::VMatrix& worldToTexture) {
    keepTexture(reinterpret_cast<ITexture*>(state.m_pSpotlightTexture));
    GModFlashlightState whole;
    std::memcpy(whole.bytes, &state, sizeof whole.bytes);
    recordState(&RenderContext::setFlashlightState, whole, worldToTexture, static_cast<ITexture*>(nullptr));
}
void QueuedRenderContext::SetFlashlightStateEx(const FlashlightState_t& state, const ::VMatrix& worldToTexture, ITexture* depthTexture) {
    keepTexture(reinterpret_cast<ITexture*>(state.m_pSpotlightTexture));
    keepTexture(depthTexture);
    GModFlashlightState whole;
    std::memcpy(whole.bytes, &state, sizeof whole.bytes);
    recordState(&RenderContext::setFlashlightState, whole, worldToTexture, depthTexture);
}
// The tone mapping state is the game thread's (ToneMapping, as stock's CMatRenderContextBase keeps it in the queued
// context); only the scale it arrives at goes to the render thread.
void QueuedRenderContext::SetToneMappingScaleLinear(const Vector& scale) {
    toneMapping_.noteSent(scale);
    recordState(&RenderContext::SetToneMappingScaleLinear, scale);
}
Vector QueuedRenderContext::GetToneMappingScaleLinear() { return toneMapping_.lastSent(); }
void QueuedRenderContext::ResetToneMappingScale(float monoScale) { SetToneMappingScaleLinear(toneMapping_.reset(monoScale)); }
void QueuedRenderContext::SetGoalToneMappingScale(float monoScale) { toneMapping_.setGoal(monoScale); }
void QueuedRenderContext::TurnOnToneMapping() {
    Vector scale;
    if (toneMapping_.advance(scale)) SetToneMappingScaleLinear(scale);
}

// ---- meshes, buffers and drawing

IMesh* QueuedRenderContext::CreateStaticMesh(VertexFormat_t format, const char* textureBudgetGroup, IMaterial*) {
    auto* mesh = new QueuedMesh(*this, format, false);
    staticMeshes_.insert(mesh);
    auto* command = queue_.recording().append<CreateStaticCommand>(&runCreateStatic);
    command->mesh = mesh;
    command->format = format;
    command->group = copyString(textureBudgetGroup);
    return mesh;
}

void QueuedRenderContext::DestroyStaticMesh(IMesh* mesh) {
    auto* ours = reinterpret_cast<QueuedMesh*>(mesh);
    if (staticMeshes_.erase(ours) == 0) {
        sync([mesh](RenderContext& context) { context.destroyStaticMeshRecorded(mesh); });
        return;
    }
    if (lastStaticMesh_ == mesh) lastStaticMesh_ = nullptr;
    queue_.recording().append<MeshCommand>(&runDestroyStatic)->mesh = ours;
    queue_.recording().retain(ours, &deleteMesh);
}

IMesh* QueuedRenderContext::GetDynamicMesh(bool buffered, IMesh* vertexOverride, IMesh* indexOverride, IMaterial* autoBind) {
    return GetDynamicMeshEx(0, buffered, vertexOverride, indexOverride, autoBind);
}

IMesh* QueuedRenderContext::GetDynamicMeshEx(VertexFormat_t format, bool buffered, IMesh* vertexOverride, IMesh* indexOverride, IMaterial* autoBind) {
    if (autoBind) Bind(autoBind, nullptr);
    if (!currentMaterial_) return nullptr;
    settleBind();
    // A mesh in the bound material's own format needs the format, which a loading material only has when its load has ended: the
    // game thread waits for it (as it did for the shader's first snapshots) and the bind is made again with the real material.
    if (currentHidden_ && format == 0) {
        currentMaterial_->Precache();
        bindMaterial(*currentMaterial_, lastProxyData_);
    }
    // The vertex layout sa12's dynamic mesh takes: the material's format without compression, with bone weights when the requested
    // format or the context has bones.
    VertexFormat_t layout = format ? format : currentMaterial_->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
    const int boneWeights = dynamicBoneWeights(numBones_);
    const int bones = (std::max)(boneWeights, format != 0 ? NumBoneWeights(format) : 0);
    layout &= ~VERTEX_BONE_WEIGHT_MASK;
    if (bones > 0) layout |= VERTEX_BONEWEIGHT(2) | VERTEX_BONE_INDEX;
    dynamicMesh_->beginDynamic(format, boneWeights, layout, vertexOverride, indexOverride);
    dynamicBuffered_ = buffered;
    return dynamicMesh_.get();
}

void QueuedRenderContext::drawMesh(QueuedMesh& mesh, int firstIndex, int indexCount) {
    if (mesh.IsDynamic()) {
        drawDynamic(mesh, firstIndex, indexCount);
        return;
    }
    settleBind();
    if (currentHidden_) return;
    auto* command = queue_.recording().append<MeshCommand>(&runDrawStatic, CommandKind::Draw);
    command->mesh = &mesh;
    command->first = firstIndex;
    command->count = indexCount;
}

namespace {
// The lowest and highest vertex `count` indices name; SSE2 has signed 16-bit min/max only, so the sign bit is flipped around them.
void indexBounds(const uint16_t* in, int count, uint16_t& low, uint16_t& high) {
    const __m128i flip = _mm_set1_epi16(static_cast<short>(0x8000));
    __m128i lo = _mm_set1_epi16(0x7FFF), hi = _mm_set1_epi16(static_cast<short>(0x8000));
    int i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m128i v = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(in + i)), flip);
        lo = _mm_min_epi16(lo, v);
        hi = _mm_max_epi16(hi, v);
    }
    alignas(16) int16_t los[8], his[8];
    _mm_store_si128(reinterpret_cast<__m128i*>(los), lo);
    _mm_store_si128(reinterpret_cast<__m128i*>(his), hi);
    int l = 0xFFFF, h = 0;
    for (int k = 0; k < 8; ++k) {
        l = (std::min)(l, static_cast<int>(static_cast<uint16_t>(los[k] ^ 0x8000)));
        h = (std::max)(h, static_cast<int>(static_cast<uint16_t>(his[k] ^ 0x8000)));
    }
    for (; i < count; ++i) {
        l = (std::min)(l, static_cast<int>(in[i]));
        h = (std::max)(h, static_cast<int>(in[i]));
    }
    low = static_cast<uint16_t>(l);
    high = static_cast<uint16_t>(h);
}

void copyRebased(uint16_t* out, const uint16_t* in, int count, uint16_t base) {
    if (base == 0) {
        std::memcpy(out, in, static_cast<size_t>(count) * sizeof(uint16_t));
        return;
    }
    const __m128i sub = _mm_set1_epi16(static_cast<short>(base));
    int i = 0;
    for (; i + 8 <= count; i += 8)
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + i), _mm_sub_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(in + i)), sub));
    for (; i < count; ++i) out[i] = static_cast<uint16_t>(in[i] - base);
}
}   // namespace

void QueuedRenderContext::tallyDynamic(bool again, int indices, size_t vertexBytes) {
    DynamicTally& t = dynamicTally_;
    ++t.draws;
    t.again += again ? 1 : 0;
    t.indices += static_cast<uint64_t>(indices);
    t.vertexBytes += vertexBytes;
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (t.since == 0) t.since = now;
    if (now - t.since < 10) return;
    Note("dynamic draws in the last %lld s: %llu (%llu sent a drawn mesh's data again), %.1f M indices, %.1f MB vertices sent",
         static_cast<long long>(now - t.since), static_cast<unsigned long long>(t.draws), static_cast<unsigned long long>(t.again),
         double(t.indices) / 1e6, double(t.vertexBytes) / 1e6);
    t = DynamicTally{};
    t.since = now;
}

bool QueuedRenderContext::isStaticMesh(const IMesh* mesh) const {
    if (!mesh) return false;
    if (mesh == lastStaticMesh_) return true;
    if (staticMeshes_.count(reinterpret_cast<QueuedMesh*>(const_cast<IMesh*>(mesh))) == 0) return false;
    lastStaticMesh_ = mesh;
    return true;
}

bool QueuedRenderContext::drawsWorldSurfaces(const QueuedMesh& mesh) const {
    if (mesh.primitive() != MATERIAL_TRIANGLES || !mesh.vertexOverride()) return false;
    if (flashlightMode_ || depthOverridden_ || scissorEnabled_ || numBones_ != 0 || !recordsSceneView() || !modelMatrixIsIdentity()) return false;
    return isStaticMesh(mesh.vertexOverride());
}

// The engine draws the world's surfaces as triangle lists it writes each view over the vertices of static meshes. An additive
// flashlight pass over them, a mirrored cull and everything that keeps a pixel from being written are left out.
void QueuedRenderContext::offerWorldTriangles(QueuedMesh& mesh, int firstIndex, int indexCount) {
    if (!worldTriangleSink_ || !worldTriangleSink_->wantsTriangles() || cullMode_ != MATERIAL_CULLMODE_CCW || !drawsWorldSurfaces(mesh)) return;
    auto* vertices = reinterpret_cast<QueuedMesh*>(mesh.vertexOverride());
    const QueuedMesh* indexMesh = &mesh;
    if (IMesh* override = mesh.indexOverride()) {
        indexMesh = reinterpret_cast<const QueuedMesh*>(override);
        if (!isStaticMesh(override)) return;
    }
    if (firstIndex < 0) {
        firstIndex = 0;
        indexCount = indexMesh->pendingIndices();
    }
    if (indexCount < 3 || firstIndex + indexCount > indexMesh->pendingIndices()) return;
    worldTriangleSink_->worldTriangles(*this, {*currentMaterial_, *vertices, indexMesh->indexData() + firstIndex, indexCount});
}

void QueuedRenderContext::drawDynamic(QueuedMesh& mesh, int firstIndex, int indexCount) {
    const bool again = mesh.isDrawn();
    mesh.drawn();
    settleBind();
    if (!currentMaterial_ || currentHidden_) return;
    if (!worldDrawnInView() && drawsWorldSurfaces(mesh)) {
        worldDepthClears_ = sceneDepthClears_;
        if (worldBeginHook_) worldBeginHook_(worldHookUser_, *this);
    }
    offerWorldTriangles(mesh, firstIndex, indexCount);
    FrameBuffer& buffer = queue_.recording();
    auto* command = buffer.append<DynamicCommand>(&runDynamic);
    buffer.markLast(CommandKind::Draw);
    DynamicDraw& draw = command->draw;
    draw = DynamicDraw();
    // The layout the vertices were written in, which need not be the material's any more.
    draw.format = mesh.vertexOverride() ? mesh.requestedFormat() : mesh.GetVertexFormat();
    draw.boneWeights = mesh.requestedBoneWeights();
    draw.buffered = dynamicBuffered_;
    draw.primitive = mesh.primitive();
    draw.vertexBytes = mesh.vertexBytes();
    draw.firstIndex = firstIndex;
    draw.indexDrawCount = indexCount;
    command->vertexOverride = nullptr;
    command->indexOverride = nullptr;

    // The render thread reads the vertices and indices where the game wrote them; the buffer keeps that memory (batch_memory.h).
    // The same data in the same recording buffer: it draws the range from what it uploaded for the last draw.
    const uint64_t serial = queue_.bufferSerial();
    QueuedMesh::Sent& sent = mesh.sent;
    const bool repeat = sent.serial == serial && sent.version == mesh.dataVersion();

    // A range of a mesh's own indices: the engine appends batch after batch to one dynamic mesh and draws each new batch's range,
    // so only that range and the vertices it names are sent (sending the whole mesh each time made the uploads grow with the square
    // of the batches: 13 M indices a frame over a city). The indices are rebased on the first vertex sent, in a copy unless that is
    // the mesh's first, and drawn from 0.
    const int pendingIndices = mesh.pendingIndices();
    if (!repeat && !mesh.indexOverride() && firstIndex >= 0 && indexCount > 0 && firstIndex + indexCount <= pendingIndices &&
        draw.primitive != MATERIAL_POINTS && (firstIndex > 0 || indexCount < pendingIndices)) {
        const uint16_t* source = mesh.indexData() + firstIndex;
        uint16_t low = 0, high = 0;
        IMesh* vertexOverride = mesh.vertexOverride();
        const bool ownVertices = !vertexOverride && mesh.pendingVertices() > 0;
        if (ownVertices) indexBounds(source, indexCount, low, high);
        if (!ownVertices || high < mesh.pendingVertices()) {
            if (vertexOverride) {
                auto* ours = reinterpret_cast<QueuedMesh*>(vertexOverride);
                if (isStaticMesh(ours)) command->vertexOverride = ours;
                else draw.vertexOverride = vertexOverride;
            } else if (ownVertices) {
                mesh.writeKept();
                mesh.keepVertices(buffer, serial);
                draw.vertices = mesh.vertexData() + static_cast<size_t>(low) * mesh.vertexBytes();
                draw.vertexCount = high - low + 1;
            }
            if (low == 0) {
                mesh.keepIndices(buffer, serial);
                draw.indices = source;
            } else {
                auto* indices = static_cast<uint16_t*>(buffer.allocateData(static_cast<size_t>(indexCount) * sizeof(uint16_t)));
                copyRebased(indices, source, indexCount, low);
                draw.indices = indices;
            }
            draw.indexCount = indexCount;
            draw.firstIndex = 0;
            sent.serial = ~0ull;   // the render thread gets one range: a later draw of this data sends its own
            tallyDynamic(false, indexCount, static_cast<size_t>(draw.vertexCount) * draw.vertexBytes);
            return;
        }
    }

    if (IMesh* override = mesh.vertexOverride()) {
        auto* ours = reinterpret_cast<QueuedMesh*>(override);
        if (isStaticMesh(ours)) command->vertexOverride = ours;
        else draw.vertexOverride = override;
    } else if (mesh.pendingVertices() > 0) {
        mesh.keepVertices(buffer, serial);
        draw.vertices = mesh.vertexData();
        draw.vertexCount = mesh.pendingVertices();
        if (const std::vector<KeptSpan>& kept = mesh.keptVertices(); !kept.empty()) {
            auto* spans = static_cast<KeptSpan*>(buffer.allocateData(kept.size() * sizeof(KeptSpan)));
            std::copy(kept.begin(), kept.end(), spans);
            draw.kept = spans;
            draw.keptCount = static_cast<int>(kept.size());
            for (const KeptSpan& span : kept) {
                ++span.block->users;
                buffer.retain(span.block, [](void* block) { ReleaseKeptVertices(static_cast<KeptVertices*>(block)); });
            }
        }
    }
    if (IMesh* override = mesh.indexOverride()) {
        auto* ours = reinterpret_cast<QueuedMesh*>(override);
        if (isStaticMesh(ours)) command->indexOverride = ours;
        else draw.indexOverride = override;
    } else if (mesh.pendingIndices() > 0) {
        mesh.keepIndices(buffer, serial);
        draw.indices = mesh.indexData();
        draw.indexCount = mesh.pendingIndices();
    }
    draw.repeat = repeat;
    sent = {serial, mesh.dataVersion()};
    tallyDynamic(again && !repeat, repeat ? 0 : draw.indexCount, repeat ? 0 : static_cast<size_t>(draw.vertexCount) * draw.vertexBytes);
}

// The engine fills the colour meshes of static props on the thread that has read their file (engine.dll 0x10C830): what such a
// thread records of a static mesh waits for the game thread, which has it recorded before the mesh is drawn or destroyed.
void QueuedRenderContext::recordPrimitive(QueuedMesh& mesh, MaterialPrimitiveType_t type) {
    if (!queue_.onRecorder()) {
        queue_.recordLater([this, &mesh, type] { recordPrimitive(mesh, type); });
        return;
    }
    auto* command = queue_.recording().append<MeshCommand>(&runPrimitive);
    command->mesh = &mesh;
    command->type = type;
}

void QueuedRenderContext::recordColorMesh(QueuedMesh& mesh, IMesh* colorMesh, int vertexOffset) {
    auto* command = queue_.recording().append<SideMeshCommand>(&runSideMesh);
    const bool ours = isStaticMesh(colorMesh);
    *command = {&mesh, ours ? reinterpret_cast<QueuedMesh*>(colorMesh) : nullptr, ours ? nullptr : colorMesh, vertexOffset, false};
}

void QueuedRenderContext::recordFlexMesh(QueuedMesh& mesh, IMesh* flexMesh, int vertexOffset) {
    if (flexMesh && flexMesh == flexMesh_.get()) {
        FrameBuffer& buffer = queue_.recording();
        auto* upload = buffer.append<FlexUploadCommand>(&runFlexUpload);
        flexMesh_->writeKept();
        flexMesh_->keepVertices(buffer, queue_.bufferSerial());
        *upload = {&mesh, flexMesh_.get(), flexMesh_->vertexData(), flexMesh_->pendingVertices(), flexMesh_->vertexBytes(), vertexOffset};
        return;
    }
    auto* command = queue_.recording().append<SideMeshCommand>(&runSideMesh);
    const bool ours = isStaticMesh(flexMesh);
    *command = {&mesh, ours ? reinterpret_cast<QueuedMesh*>(flexMesh) : nullptr, ours ? nullptr : flexMesh, vertexOffset, true};
}

void QueuedRenderContext::recordUpload(QueuedMesh& mesh, int firstVertex, int vertexCount, int firstIndex, int indexCount, bool modify) {
    if (!queue_.onRecorder()) {
        queue_.recordLater([=, this, &mesh] { recordUpload(mesh, firstVertex, vertexCount, firstIndex, indexCount, modify); });
        return;
    }
    FrameBuffer& buffer = queue_.recording();
    auto* command = buffer.append<UploadCommand>(&runUpload);
    const size_t vertexBytes = static_cast<size_t>(vertexCount) * mesh.vertexBytes();
    const size_t indexBytes = static_cast<size_t>(indexCount) * sizeof(uint16_t);
    uint8_t* vertices = vertexBytes ? static_cast<uint8_t*>(buffer.allocateData(vertexBytes)) : nullptr;
    uint16_t* indices = indexBytes ? static_cast<uint16_t*>(buffer.allocateData(indexBytes)) : nullptr;
    if (vertices) std::memcpy(vertices, mesh.vertexData() + static_cast<size_t>(firstVertex) * mesh.vertexBytes(), vertexBytes);
    if (indices) std::memcpy(indices, mesh.indexData() + firstIndex, indexBytes);
    *command = {&mesh, vertices, indices, firstVertex, vertexCount, firstIndex, indexCount, mesh.vertexBytes(), modify};
}

IMesh* QueuedRenderContext::GetFlexMesh() {
    if (!flexMesh_) {
        sync([this](RenderContext& context) {
            if (IMesh* real = context.GetFlexMesh()) flexFormat_ = real->GetVertexFormat();
        });
        if (!flexFormat_) return nullptr;
        flexMesh_ = std::make_unique<QueuedMesh>(*this, flexFormat_, true);
    }
    flexMesh_->beginDynamic(flexFormat_, 0, flexFormat_, nullptr, nullptr);
    return flexMesh_.get();
}
IVertexBuffer* QueuedRenderContext::CreateStaticVertexBuffer(VertexFormat_t format, int vertexCount, const char* budgetGroup) {
    IVertexBuffer* buffer = nullptr;
    sync([&](RenderContext& context) { buffer = context.CreateStaticVertexBuffer(format, vertexCount, budgetGroup); });
    return buffer;
}
IIndexBuffer* QueuedRenderContext::CreateStaticIndexBuffer(MaterialIndexFormat_t format, int indexCount, const char* budgetGroup) {
    IIndexBuffer* buffer = nullptr;
    sync([&](RenderContext& context) { buffer = context.CreateStaticIndexBuffer(format, indexCount, budgetGroup); });
    return buffer;
}
void QueuedRenderContext::DestroyVertexBuffer(IVertexBuffer* buffer) {
    sync([buffer](RenderContext& context) { context.DestroyVertexBuffer(buffer); });
}
void QueuedRenderContext::DestroyIndexBuffer(IIndexBuffer* buffer) {
    sync([buffer](RenderContext& context) { context.DestroyIndexBuffer(buffer); });
}
// The game writes into a front over its own memory (queued_dynamic_buffers.h); null when the shader API has no dynamic buffer to back it.
IVertexBuffer* QueuedRenderContext::GetDynamicVertexBuffer(int streamId, VertexFormat_t format, bool buffered) {
    const DynamicVertexKey key{streamId, format, buffered};
    if (auto found = dynamicVertexBuffers_.find(key); found != dynamicVertexBuffers_.end()) return found->second.get();
    int capacity = 0;
    sync([&](RenderContext& context) {
        if (IVertexBuffer* twin = context.GetDynamicVertexBuffer(streamId, format, buffered)) capacity = twin->GetRoomRemaining();
    });
    if (capacity <= 0) return nullptr;
    auto front = std::make_unique<DynamicVertexFront>(queue_, format, capacity, [=](void* executor) { return contextOf(executor).GetDynamicVertexBuffer(streamId, format, buffered); });
    return dynamicVertexBuffers_.emplace(key, std::move(front)).first->second.get();
}

IIndexBuffer* QueuedRenderContext::GetDynamicIndexBuffer(MaterialIndexFormat_t format, bool buffered) {
    if (auto found = dynamicIndexBuffers_.find(buffered); found != dynamicIndexBuffers_.end()) return found->second.get();
    int capacity = 0;
    sync([&](RenderContext& context) {
        if (IIndexBuffer* twin = context.GetDynamicIndexBuffer(format, buffered)) capacity = twin->GetRoomRemaining();
    });
    if (capacity <= 0) return nullptr;
    auto front = std::make_unique<DynamicIndexFront>(queue_, capacity, [=](void* executor) { return contextOf(executor).GetDynamicIndexBuffer(format, buffered); });
    return dynamicIndexBuffers_.emplace(buffered, std::move(front)).first->second.get();
}

struct BindVertexCommand {
    DynamicVertexFront* front;   // null: `buffer` is the game's own (static) buffer
    int streamId;
    IVertexBuffer* buffer;
    int offsetInBytes, firstVertex, vertexCount;
    VertexFormat_t format;
    int repetitions;
};
void runBindVertex(void* executor, const void* payload) {
    const auto* command = static_cast<const BindVertexCommand*>(payload);
    IVertexBuffer* buffer = command->buffer;
    int offset = command->offsetInBytes, first = command->firstVertex;
    if (command->front) {
        const DynamicVertexFront::Bind bind = command->front->translate(executor, offset, first);
        buffer = bind.buffer;
        offset = bind.offsetInBytes;
        first = bind.firstVertex;
    }
    if (buffer) contextOf(executor).BindVertexBuffer(command->streamId, buffer, offset, first, command->vertexCount, command->format, command->repetitions);
}

struct BindIndexCommand {
    DynamicIndexFront* front;
    IIndexBuffer* buffer;
    int offsetInBytes;
};
void runBindIndex(void* executor, const void* payload) {
    const auto* command = static_cast<const BindIndexCommand*>(payload);
    IIndexBuffer* buffer = command->buffer;
    int offset = command->offsetInBytes;
    if (command->front) {
        const DynamicIndexFront::Bind bind = command->front->translate(executor, offset);
        buffer = bind.buffer;
        offset = bind.offsetInBytes;
    }
    if (buffer) contextOf(executor).BindIndexBuffer(buffer, offset);
}

void QueuedRenderContext::BindVertexBuffer(int streamId, IVertexBuffer* buffer, int offsetInBytes, int firstVertex, int vertexCount, VertexFormat_t format, int repetitions) {
    DynamicVertexFront* front = nullptr;
    for (auto& entry : dynamicVertexBuffers_)
        if (entry.second.get() == buffer) front = entry.second.get();
    *queue_.recording().append<BindVertexCommand>(&runBindVertex) = {front, streamId, buffer, offsetInBytes, firstVertex, vertexCount, format, repetitions};
}

void QueuedRenderContext::BindIndexBuffer(IIndexBuffer* buffer, int offsetInBytes) {
    DynamicIndexFront* front = nullptr;
    for (auto& entry : dynamicIndexBuffers_)
        if (entry.second.get() == buffer) front = entry.second.get();
    *queue_.recording().append<BindIndexCommand>(&runBindIndex) = {front, buffer, offsetInBytes};
}
void QueuedRenderContext::Draw(MaterialPrimitiveType_t primitiveType, int firstIndex, int numIndices) {
    settleBind();
    if (currentHidden_) return;
    record(&RenderContext::Draw, primitiveType, firstIndex, numIndices);
}
void QueuedRenderContext::GetMaxToRender(IMesh* mesh, bool, int* maxVertices, int* maxIndices) {
    auto* ours = reinterpret_cast<QueuedMesh*>(mesh);
    *maxVertices = ours == dynamicMesh_.get() ? (std::max)(ours->GetRoomRemaining(), 0) : kMaxDrawVertices;
    *maxIndices = kMaxDrawIndices;
}
int QueuedRenderContext::GetMaxVerticesToRender(IMaterial* material) { return MaxVerticesToRender(material); }
int QueuedRenderContext::GetMaxIndicesToRender() { return kMaxDrawIndices; }
void QueuedRenderContext::DrawScreenSpaceQuad(IMaterial* material) {
    if (!material) return;
    bindMaterial(*materialOf(material), nullptr);
    if (currentHidden_) return;
    record(&RenderContext::drawBoundScreenSpaceQuad);
}

void QueuedRenderContext::DrawScreenSpaceRectangle(IMaterial* material, int destx, int desty, int width, int height, float srcX0, float srcY0, float srcX1,
                                                   float srcY1, int srcWidth, int srcHeight, void* clientRenderable, int xDice, int yDice) {
    if (!material) return;
    // The client hands its world entity here for the proxies of the material: dev/engine_post gets its UV transform, its bloom and
    // its colour correction from one, and a proxy of an entity does nothing when it is given none.
    bindMaterial(*materialOf(material), clientRenderable);
    if (currentHidden_) return;
    record(&RenderContext::drawBoundScreenSpaceRectangle, destx, desty, width, height, srcX0, srcY0, srcX1, srcY1, srcWidth, srcHeight, xDice, yDice);
}
// The batch is kept as its two meshes; every DrawBatch makes the dynamic mesh over them again, so a dynamic mesh the game asked for
// in between does not change what the batch draws. The meshes are the game's static meshes (their twins are drawn) or the dynamic mesh
// itself for the indices (its recorded indices are sent with each draw).
void QueuedRenderContext::BeginBatch(IMesh* indices) { batchIndices_ = indices; }

void QueuedRenderContext::BindBatch(IMesh* vertices, IMaterial* autoBind) {
    batchVertices_ = vertices;
    batchBound_ = true;
    if (autoBind) Bind(autoBind, nullptr);
}

void QueuedRenderContext::DrawBatch(int firstIndex, int numIndices) {
    if (!batchBound_) {
        Warn("DrawBatch missing m_pBatchMesh\n");
        return;
    }
    if (IMesh* mesh = GetDynamicMeshEx(0, false, batchVertices_, batchIndices_, nullptr)) mesh->Draw(firstIndex, numIndices);
}

void QueuedRenderContext::EndBatch() {
    batchIndices_ = nullptr;
    batchVertices_ = nullptr;
    batchBound_ = false;
}
ICallQueue* QueuedRenderContext::GetCallQueue() { return nullptr; }

// ---- selection mode, occlusion queries, deformations

int QueuedRenderContext::SelectionMode(bool selectionMode) {
    int result = 0;
    sync([&](RenderContext& context) { result = context.SelectionMode(selectionMode); });
    return result;
}
void QueuedRenderContext::SelectionBuffer(unsigned int* buffer, int size) {
    sync([=](RenderContext& context) { context.SelectionBuffer(buffer, size); });
}
// As stock's queued context: the handle is made here and its shader API queries on the render thread; a result read
// answers the last one that came back and has the render thread take in newer ones. Neither waits for the render thread.
OcclusionQueryObjectHandle_t QueuedRenderContext::CreateOcclusionQueryObject() {
    const OcclusionQueryObjectHandle_t query = queries_.create();
    record(&RenderContext::makeOcclusionQueries, query);
    return query;
}
void QueuedRenderContext::ResetOcclusionQueryObject(OcclusionQueryObjectHandle_t query) {
    record(&RenderContext::ResetOcclusionQueryObject, query);
}
int QueuedRenderContext::OcclusionQuery_GetNumPixelsRendered(OcclusionQueryObjectHandle_t query) {
    record(&RenderContext::pollOcclusionQuery, query);
    return queries_.lastResult(query);
}
void QueuedRenderContext::PushDeformation(const DeformationBase_t* deformation) {
    if (!deformation) return;
    auto* command = queue_.recording().append<DeformationCommand>(&runPushDeformation, CommandKind::State);
    std::memcpy(command->bytes, deformation, sizeof command->bytes);
    ++deformations_;
}
void QueuedRenderContext::PopDeformation() {
    if (deformations_ == 0) return;
    --deformations_;
    recordState(&RenderContext::PopDeformation);
}
int QueuedRenderContext::GetNumActiveDeformations() const { return deformations_; }

// ---- morphs: the data is made here, the weights and the draws run on the render thread

IMorph* QueuedRenderContext::CreateMorph(MorphFormat_t format, const char*) {
    if (!morphs_ || format == 0) {
        Warn("CreateMorph invalid input\n");
        return nullptr;
    }
    GmodMorph* morph = morphs_->CreateMorph();
    morph->SetMorphFormat(static_cast<int>(format));
    return reinterpret_cast<IMorph*>(morph);
}
void QueuedRenderContext::DestroyMorph(IMorph* morph) {
    if (morph) record(&RenderContext::DestroyMorph, morph);   // the render thread may still draw with it
}
void QueuedRenderContext::BindMorph(IMorph* morph) { record(&RenderContext::BindMorph, morph); }
void QueuedRenderContext::SetFlexWeights(int firstWeight, int count, const MorphWeight_t* weights) {
    FrameBuffer& buffer = queue_.recording();
    auto* command = buffer.append<FlexWeightsCommand>(&runFlexWeights);
    const size_t bytes = static_cast<size_t>((std::max)(count, 0)) * sizeof(MorphWeight_t);
    auto* copy = static_cast<MorphWeight_t*>(buffer.allocateData(bytes));
    if (bytes) std::memcpy(copy, weights, bytes);
    *command = {firstWeight, count, copy};
}
void QueuedRenderContext::BeginMorphAccumulation() {
    morphList_.count = 0;
    record(&RenderContext::BeginMorphAccumulation);
}
void QueuedRenderContext::EndMorphAccumulation() { record(&RenderContext::EndMorphAccumulation); }
void QueuedRenderContext::AccumulateMorph(IMorph* morph, int count, const MorphWeight_t* weights) {
    if (!morph || count < 0) return;
    const auto* weightSpan = reinterpret_cast<const MorphWeight*>(weights);
    auto* target = reinterpret_cast<Morph*>(morph);
    if (MorphManager::wouldJoin(morphList_, *target, std::span<const MorphWeight>(weightSpan, static_cast<size_t>(count))))
        morphList_.morphs[morphList_.count++] = target;
    FrameBuffer& buffer = queue_.recording();
    auto* command = buffer.append<AccumulateMorphCommand>(&runAccumulateMorph);
    const size_t bytes = static_cast<size_t>(count) * sizeof(MorphWeight_t);
    auto* copy = static_cast<MorphWeight_t*>(buffer.allocateData(bytes));
    if (bytes) std::memcpy(copy, weights, bytes);
    *command = {morph, count, copy};
}
bool QueuedRenderContext::GetMorphAccumulatorTexCoord(Vector2D* texCoord, IMorph* morph, int vertex) {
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
// Making and filling a lookup answers the caller and touches the device, so it runs at once on the render thread (the game does it
// when a color_correction entity appears, not per frame). The weights are part of the frame: they are recorded, so the pass that
// reads them sees the reset and the weights of its own frame.

void QueuedRenderContext::EnableColorCorrection(bool enable) { record(&RenderContext::EnableColorCorrection, enable); }
ColorCorrectionHandle_t QueuedRenderContext::AddLookup(const char* name) {
    ColorCorrectionHandle_t handle = 0;
    sync([&handle, name](RenderContext& context) { handle = context.AddLookup(name); });
    return handle;
}
bool QueuedRenderContext::RemoveLookup(ColorCorrectionHandle_t handle) {
    bool removed = false;
    sync([&removed, handle](RenderContext& context) { removed = context.RemoveLookup(handle); });
    return removed;
}
void QueuedRenderContext::LockLookup(ColorCorrectionHandle_t handle) {
    sync([handle](RenderContext& context) { context.LockLookup(handle); });
}
void QueuedRenderContext::LoadLookup(ColorCorrectionHandle_t handle, const char* name) {
    sync([handle, name](RenderContext& context) { context.LoadLookup(handle, name); });
}
void QueuedRenderContext::UnlockLookup(ColorCorrectionHandle_t handle) {
    sync([handle](RenderContext& context) { context.UnlockLookup(handle); });
}
void QueuedRenderContext::SetLookupWeight(ColorCorrectionHandle_t handle, float weight) { record(&RenderContext::SetLookupWeight, handle, weight); }
void QueuedRenderContext::ResetLookupWeights() { record(&RenderContext::ResetLookupWeights); }
void QueuedRenderContext::SetResetable(ColorCorrectionHandle_t handle, bool resetable) { record(&RenderContext::SetResetable, handle, resetable); }

// ---- calls the stock hardware context ignores, and render data

void QueuedRenderContext::Unused3() {}
void QueuedRenderContext::Unused4() {}
void QueuedRenderContext::Unused5() {}
void QueuedRenderContext::Unused6() {}
void QueuedRenderContext::Unused7() {}
void QueuedRenderContext::Unused8() {}
void QueuedRenderContext::Unidentified195() { unsupported("IMatRenderContext slot 195"); }
void QueuedRenderContext::SetFullScreenDepthTextureValidityFlag(bool) {}
void QueuedRenderContext::SetNonInteractivePacifierTexture(ITexture* texture, float normalizedX, float normalizedY, float normalizedSize) {
    keepTexture(texture);
    record(&RenderContext::SetNonInteractivePacifierTexture, texture, normalizedX, normalizedY, normalizedSize);
}
void QueuedRenderContext::SetNonInteractiveTempFullscreenBuffer(ITexture* texture, MaterialNonInteractiveMode_t mode) {
    keepTexture(texture);
    record(&RenderContext::SetNonInteractiveTempFullscreenBuffer, texture, mode);
}
void QueuedRenderContext::EnableNonInteractiveMode(MaterialNonInteractiveMode_t mode) { record(&RenderContext::EnableNonInteractiveMode, mode); }
void QueuedRenderContext::RefreshFrontBufferNonInteractive() { record(&RenderContext::RefreshFrontBufferNonInteractive); }
void* QueuedRenderContext::LockRenderData(int sizeInBytes) {
    return renderData_.lock(sizeInBytes);
}
void QueuedRenderContext::UnlockRenderData(void*) {}
void QueuedRenderContext::AddRefRenderData() {}
void QueuedRenderContext::ReleaseRenderData() {}
bool QueuedRenderContext::IsRenderData(const void* data) const {
    return renderData_.contains(data);
}
void QueuedRenderContext::PrintfVA(char*, va_list) {}
void QueuedRenderContext::Printf(const char*, ...) {}
float QueuedRenderContext::Knob(char*, float*) { return 0.0f; }

}   // namespace g64ms
