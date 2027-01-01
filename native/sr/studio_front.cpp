#include "studio_front.h"

#include "bone_box.h"
#include "bone_pose.h"
#include "lighting.h"
#include "triangles.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <intrin.h>
#include <thread>
#include <utility>

namespace sr {

namespace {

static_assert(sizeof(BoneMatrix) == sizeof(Matrix3x4), "bone matrices are passed as matrix3x4_t arrays");

constexpr char kInterfaceVersion[] = "VStudioRender025";
constexpr int kInitOk = 1;                                  // InitReturnVal_t::INIT_OK
constexpr int kDrawEntitiesBones = 2;
constexpr int kDrawEntitiesHitboxes = 3;
constexpr int kDrawNoDecals = 0x800;
constexpr int kDrawShadowPassMask = kDrawShadowDepthTexture | kDrawSsaoDepthTexture;   // stock skips decals and shadows in these passes
constexpr std::chrono::hours kLoadTimeout{1};                // LoadModel is synchronous in stock; the wait ends when the build does

// Stock's SetAmbientLightColors(Vector*) stores w = 1.
constexpr float kAmbientAlpha = 1.0f;

// The six cube directions GetAmbientLightDirections returns (stock's table at 0x1800A83C0).
const Vec3 kAmbientDirections[kAmbientCubeSides] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};

// The .vtx a rebuild of `model` reads: the copy LoadModel kept, or null for a model without one.
const void* optimizedDataOf(const HardwareModel& model) {
    return model.optimizedData.empty() ? nullptr : model.optimizedData.data();
}

// Tells props and their looks apart (pictureOf); not a hash for storage.
uint64_t hashBytes(const void* data, size_t size, uint64_t seed) {
    const auto mix = [](uint64_t hash, uint64_t word) {
        hash = (hash ^ word) * 0xFF51AFD7ED558CCDull;
        return hash ^ hash >> 32;
    };
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t hash = mix(0xCBF29CE484222325ull, seed);
    for (size_t i = 0; i < size; i += sizeof(uint64_t)) {
        uint64_t word = 0;
        std::memcpy(&word, bytes + i, std::min(sizeof word, size - i));
        hash = mix(hash, word);
    }
    return hash;
}

const BoneMatrix* asBones(const Matrix3x4* matrices) { return reinterpret_cast<const BoneMatrix*>(matrices); }

// The model's render box: the view box, or the hull for a model without one (the engine culls static props with the same box).
struct RenderBox {
    const Vec3& low;
    const Vec3& high;
};
RenderBox renderBox(const MdlHeader& header) {
    const bool viewBox = std::memcmp(&header.viewBbMin, &header.viewBbMax, sizeof(Vec3)) != 0;
    return viewBox ? RenderBox{header.viewBbMin, header.viewBbMax} : RenderBox{header.hullMin, header.hullMax};
}

// The radius of the sphere about the model's origin that holds its render box.
float boundingRadius(const MdlHeader& header) {
    const auto [low, high] = renderBox(header);
    const float x = std::max(std::fabs(low.x), std::fabs(high.x));
    const float y = std::max(std::fabs(low.y), std::fabs(high.y));
    const float z = std::max(std::fabs(low.z), std::fabs(high.z));
    return std::sqrt(x * x + y * y + z * z);
}

// The largest scale a model-to-world matrix applies along a model axis: the length of its longest column.
float largestScale(const Matrix3x4& m) {
    float largest = 0.0f;
    for (int column = 0; column < 3; ++column)
        largest = std::max(largest, m[0][column] * m[0][column] + m[1][column] * m[1][column] + m[2][column] * m[2][column]);
    return std::sqrt(largest);
}

bool openFiles(const PrepareInputs& inputs, MdlView* mdl, VvdView* vvd, VtxView* vtx, std::string* error) {
    return mdl->open(inputs.mdl.get(), inputs.mdlSize, error) && vvd->open(inputs.vvd.get(), inputs.vvdSize, error) && vtx->open(inputs.vtx.get(), inputs.vtxSize, *mdl, error);
}

bool openHeader(const void* studioHdr, MdlView* view) {
    const size_t length = static_cast<size_t>(static_cast<const MdlHeader*>(studioHdr)->length);
    std::string error;
    return view->open(studioHdr, length, &error);
}

// The light flags SetLocalLights stores: one bit per non-zero attenuation term (stock 0x180028450).
uint32_t attenuationFlags(const LightDesc& light) {
    return (light.attenuation0 != 0.0f ? 1u : 0u) | (light.attenuation1 != 0.0f ? 2u : 0u) | (light.attenuation2 != 0.0f ? 4u : 0u);
}

}   // namespace

void StudioRenderFront::attach(const FrontServices& services) {
    services_ = services;
    proxyChanges_ = services.front->proxyChanges();
    build_.emplace(*services.jobs, *services.materials, *services.geometry);
    extension_.attach(*build_, services.hardwareBones, [this](const char* what) { report(what); });
    drawer_.emplace(*services.front, *services.jobs, services.mode);
    // Connect runs on the game thread, the only thread that adds to the drawer's open batch.
    gameThread_ = std::this_thread::get_id();
    services.front->setPendingFlush([](void* self) {
        auto& front = *static_cast<StudioRenderFront*>(self);
        if (front.drawer_ && std::this_thread::get_id() == front.gameThread_) front.drawer_->flush();
    }, this);
    cvars_.registerWith(services.cvar);
    if (services.textures) glint_ = std::make_unique<EyeGlint>(*services.textures);
}

void StudioRenderFront::report(const std::string& message) const {
    if (services_ && services_->log) services_->log(message);
}

bool StudioRenderFront::Connect(CreateInterfaceFn factory) {
    FrontServices services;
    if (!provider_ || !provider_->connect(factory, &services)) return false;
    attach(services);
    return true;
}

void StudioRenderFront::Disconnect() {
    cvars_.unregisterAll();
    glint_.reset();
    if (services_ && services_->front) {
        services_->front->finish();   // the frames in flight draw decals and models the drawer keeps alive
        services_->front->setPendingFlush(nullptr, nullptr);
    }
    if (drawer_) drawer_->awaitJobs();   // this DLL may be unloaded next
    drawer_.reset();
    extension_.detach();
    releaseArrivedMaterials(true);
    build_.reset();
    services_.reset();
    if (provider_) provider_->disconnect();
}

void* StudioRenderFront::QueryInterface(const char* interfaceName) {
    if (!interfaceName) return nullptr;
    if (std::strcmp(interfaceName, kInterfaceVersion) == 0) return static_cast<IStudioRenderGMod*>(this);
    // Asked for while the interfaces are being connected, in no fixed order: answered before this object is connected itself.
    if (std::strcmp(interfaceName, g64dc::ext::kStudioRenderName) == 0) return static_cast<g64dc::ext::IG64StudioRender*>(&extension_);
    return nullptr;
}

int StudioRenderFront::Init() {
    if (services_ && services_->direct) services_->direct->loadDebugMaterials();
    return kInitOk;
}
void StudioRenderFront::Shutdown() {
    if (services_ && services_->direct) services_->direct->releaseDebugMaterials();
    if (glint_) glint_->destroy();
}

void StudioRenderFront::BeginFrame() {
    if (!drawer_) return;
    if (glint_) glint_->create();
    if (services_ && services_->cvar) drawer_->setMode(cvars_.queued() && services_->front->recordsAsynchronously() ? StudioDrawer::Mode::Parallel : StudioDrawer::Mode::Inline);
    drawer_->releaseFinishedFrames(&retired_);
    releaseArrivedMaterials(false);
    inFrame_ = true;
}

void StudioRenderFront::EndFrame() {
    if (drawer_) drawer_->flush();
    inFrame_ = false;
}

// Stock draws at the call. A draw outside BeginFrame and EndFrame (a model panel, a tool) has no EndFrame behind it to queue its batch,
// and later draws of the frame in progress must find it queued before them.
void StudioRenderFront::flushUnframedDraws() {
    if (!inFrame_) drawer_->flush();
}

void StudioRenderFront::MatStub(MaterialSystem*) {}

void StudioRenderFront::UpdateConfig(const StudioRenderConfig& config) { context_.editConfig() = config; }
void StudioRenderFront::GetCurrentConfig(StudioRenderConfig& config) { config = context_.current().config; }

bool StudioRenderFront::LoadModel(void* studioHdr, void* vtxData, StudioHardwareData* hardwareData) {
    if (!attached()) return false;
    PrepareInputs inputs;
    if (!services_->files->inputs(studioHdr, vtxData, 0, &inputs)) {
        report("LoadModel: the model's files are not available");
        return false;
    }
    inputs.options.hardwareBones = services_->hardwareBones;
    // Stock loads synchronously (T3): the build's jobs come before the background work, and this call takes part in them.
    G64Counter running = {};
    const std::shared_ptr<ModelBuild> build = build_->prepare(inputs, G64_FRAME, &running);

    FinishResult finished;
    std::string error;
    const auto deadline = std::chrono::steady_clock::now() + kLoadTimeout;
    BuildStatus status;
    for (;;) {
        status = build_->finish(*build, hardwareData, kNoBudget, &finished, &error);
        if (status != BuildStatus::Pending || std::chrono::steady_clock::now() >= deadline) break;
        if (running.pending != 0) services_->jobs->wait(running, G64_FRAME);
        else std::this_thread::yield();   // for the geometry to become resident
    }
    if (status != BuildStatus::Ready) {
        if (status == BuildStatus::Pending) build_->cancel(*build);
        report("LoadModel failed: " + (error.empty() ? std::string("timed out") : error));
        return false;
    }
    completeModel(*build, finished, static_cast<MdlHeader*>(studioHdr));
    return true;
}

void StudioRenderFront::UnloadModel(StudioHardwareData* hardwareData) {
    if (attached()) drawer_->unload(hardwareData, &retired_);
}

void StudioRenderFront::RefreshStudioHdr(void*, StudioHardwareData*) {}

void StudioRenderFront::SetEyeViewTarget(const void*, int, const Vec3& worldPosition) { context_.setEyeTarget(worldPosition); }

int StudioRenderFront::GetNumAmbientLightSamples() { return kAmbientCubeSides; }
const Vec3* StudioRenderFront::GetAmbientLightDirections() { return kAmbientDirections; }

void StudioRenderFront::SetAmbientLightColorsVec3(const Vec3* colors) {
    LightingState& lighting = context_.editLighting();
    for (int i = 0; i < kAmbientCubeSides; ++i) lighting.ambientCube[i] = {colors[i].x, colors[i].y, colors[i].z, kAmbientAlpha};
    if (attached()) services_->front->setAmbientCube(lighting.ambientCube);
}

void StudioRenderFront::SetAmbientLightColorsVec4(const Vec4* colors) {
    std::copy_n(colors, kAmbientCubeSides, context_.editLighting().ambientCube);
    if (attached()) services_->front->setAmbientCube(context_.lighting().ambientCube);
}

void StudioRenderFront::SetLocalLights(int numLights, const LightDesc* lights) {
    LightingState& lighting = context_.editLighting();
    lighting.lightCount = std::clamp(numLights, 0, kMaxLocalLights);
    for (int i = 0; i < lighting.lightCount; ++i) {
        lighting.lights[i] = lights[i];
        lighting.lights[i].flags = attenuationFlags(lights[i]);
    }
    if (attached()) services_->front->setLocalLights(lighting.lightCount, lighting.lights);
}

void StudioRenderFront::SetViewState(const Vec3& origin, const Vec3& right, const Vec3& up, const Vec3& planeNormal) {
    ViewState& view = context_.editView();
    view.origin = origin;
    view.right = right;
    view.up = up;
    view.planeNormal = planeNormal;
}

// The engine passes no delayed array when the model has no delayed flexes (engine.dll 0x1079EA).
void StudioRenderFront::LockFlexWeights(int weightCount, float** flexWeights, float** flexDelayedWeights) {
    const size_t bytes = sizeof(float) * static_cast<size_t>(std::max(weightCount, 0));
    for (float** target : {flexWeights, flexDelayedWeights}) {
        if (!target) continue;
        *target = static_cast<float*>(services_->front->allocFrameData(bytes ? bytes : sizeof(float), 16));
        std::memset(*target, 0, bytes ? bytes : sizeof(float));
    }
    lockedFlexes_ = {flexWeights ? *flexWeights : nullptr, flexDelayedWeights ? *flexDelayedWeights : nullptr, weightCount, services_->front->frameDataSerial()};
}

void StudioRenderFront::UnlockFlexWeights() {}

Matrix3x4* StudioRenderFront::LockBoneMatrices(int boneCount) {
    const size_t bytes = sizeof(BoneMatrix) * static_cast<size_t>(std::max(boneCount, 1));
    auto* bones = static_cast<Matrix3x4*>(services_->front->allocFrameData(bytes, 16));
    lockedBones_ = {bones, nullptr, boneCount, services_->front->frameDataSerial()};
    return bones;
}

void StudioRenderFront::UnlockBoneMatrices() {}

int StudioRenderFront::GetNumLods(const StudioHardwareData& hardwareData) const { return hardwareData.numLods; }

float StudioRenderFront::GetLodSwitchValue(const StudioHardwareData& hardwareData, int lod) const { return hardwareData.lods[lod].switchPoint; }

void StudioRenderFront::SetLodSwitchValue(StudioHardwareData& hardwareData, int lod, float switchValue) { hardwareData.lods[lod].switchPoint = switchValue; }

void StudioRenderFront::SetColorModulation(const float* color) { context_.setColorModulation(color); }
void StudioRenderFront::SetAlphaModulation(float alpha) { context_.setAlphaModulation(alpha); }

uint32_t StudioRenderFront::passesFor(const DrawModelInfo& info, int flags) const {
    uint32_t passes = kPassModel;
    if (flags & kDrawGenerateStats) return passes;   // stock's own way for it (0x59AF0)
    const bool shadowPass = (flags & kDrawShadowPassMask) != 0;
    if (info.decals && renderMeshCount_ == 0 && !shadowPass && !(flags & (kDrawNoDecals | kDrawTranslucentOnly))) passes |= kPassDecals;
    if (!shadows_.empty() && !shadowPass && !(flags & kDrawNoShadows)) passes |= kPassShadows;
    if ((passes & kPassDecals) && (passes & kPassShadows)) passes |= kPassLitDecals;
    return passes;
}

// The light stock sets before the decals of a model with its own (0xADE0).
LightingState StudioRenderFront::decalLightingOf(const DrawModelInfo& info) const {
    LightingState lighting;
    const bool fullbright = context_.current().config.fullbright != 0;
    for (int i = 0; i < kAmbientCubeSides; ++i) {
        const Vec3 color = fullbright ? Vec3{1, 1, 1} : info.ambientCube[i];
        lighting.ambientCube[i] = {color.x, color.y, color.z, kAmbientAlpha};
    }
    lighting.lightCount = fullbright ? 0 : std::clamp(info.localLightCount, 0, kMaxLocalLights);
    for (int i = 0; i < lighting.lightCount; ++i) {
        lighting.lights[i] = info.localLights[i];
        lighting.lights[i].flags = attenuationFlags(info.localLights[i]);
    }
    return lighting;
}

DrawArgs StudioRenderFront::argsFor(const DrawModelInfo& info, StudioHardwareData* hardware, const BoneMatrix* bones, int numBones, int flags, uint32_t passes) const {
    DrawArgs args;
    args.hardware = hardware;
    args.lod = info.lod;
    args.body = info.body;
    args.skin = info.skin;
    args.bones = bones;
    args.numBones = numBones;
    args.proxyData = info.clientEntity;
    args.flags = flags;
    args.passes = passes;
    // Baked light per vertex: static props, and entities of a $staticprop model that no moving light reaches (stock 13FD0 serves both calls).
    args.colorMeshes = !services_->colorMeshesUsed || services_->colorMeshesUsed() ? info.colorMeshes : nullptr;
    if (passes & (kPassDecals | kPassLitDecals)) {
        args.decals = decalListOf(info.decals);
        if (info.staticLighting) args.decalLighting = decalLightingOf(info);
    }
    args.eyeGlint = glint_.get();
    args.lighting = &context_.lighting();
    args.glintOptions = {cvars_.glintAlwaysDraw(), cvars_.glintProcedural(), context_.current().config.eyeGlintPixelWidthLodThreshold};
    if (passes & (kPassShadows | kPassLitDecals)) {
        args.shadows = shadows_.data();
        args.numShadows = static_cast<int>(shadows_.size());
    }
    return args;
}

std::shared_ptr<DecalList> StudioRenderFront::decalListOf(void* handle) const {
    const auto found = decalLists_.find(handle);
    return found == decalLists_.end() ? nullptr : found->second;
}

bool StudioRenderFront::drawDirect(const DrawModelInfo& info, const BoneMatrix* bones, int numBones, int flags, bool staticProp) {
    const int mode = context_.current().config.drawEntities;
    const bool debugShapes = mode == kDrawEntitiesBones || mode == kDrawEntitiesHitboxes;
    if (!debugShapes && renderMeshCount_ == 0) return false;
    // Stock tests the debug modes before the client's meshes (13FD0): bones draw unless only translucent surfaces were asked for, hitboxes
    // draw unless only translucent ones were. The client's meshes (slots 50 and 51) replace the model's own; an IMesh is a front object.
    // The client's matrix is relative to the first bone (0x65670).
    const auto placed = [&](const Matrix4x4& matrix) {
        BoneMatrix local;
        std::memcpy(&local, &matrix, sizeof local);
        return concatTransforms(bones[0], local);
    };
    const auto drawBody = [&](void* forced, void* proxyData) {
        if (debugShapes) {
            if (!(flags & kDrawTranslucentOnly)) drawDebugShapes(info, bones, numBones, mode);
            return;
        }
        DrawArgs args;
        args.proxyData = proxyData;
        OverrideState overrides = context_.current().overrides;
        if (forced) {
            overrides.forced = forced;
            overrides.forcedType = OverrideType::Normal;
        }
        for (int i = 0; i < renderMeshCount_; ++i) {
            const RenderMesh mesh = renderMeshes_[i];   // a proxy may be Lua that sets others
            if (void* material = drawer_->enterRenderMesh(context_.current(), overrides, args, mesh.material))
                services_->direct->drawRenderMesh(mesh.mesh, material, proxyData, placed(mesh.matrix));
        }
    };
    drawBody(nullptr, info.clientEntity);
    if (flags & (kDrawShadowPassMask | kDrawGenerateStats)) return true;

    // What follows the body (0x5BF30, 0x5C820). An entity with meshes of the client's shows no decals, a static prop does.
    const bool decals = info.decals && (staticProp || renderMeshCount_ == 0) && !(flags & (kDrawNoDecals | kDrawTranslucentOnly));
    const auto drawDecals = [&](uint32_t pass) {
        if (!decals) return;
        DrawArgs args = argsFor(info, static_cast<StudioHardwareData*>(info.hardwareData), bones, numBones, flags, pass);
        args.rigid = staticProp;
        drawer_->drawModel(context_, args, nullptr);
        flushUnframedDraws();
    };
    drawDecals(kPassDecals);
    if (shadows_.empty() || (flags & kDrawNoShadows)) return true;
    // The body under every flashlight, then with the material of every shadow that has one (0xDB40).
    const std::vector<ShadowCaster> shadows = shadows_;
    bool lit = false;
    for (const ShadowCaster& shadow : shadows) {
        if (shadow.material || !shadow.state.hasFlashlightState) continue;
        services_->direct->setFlashlight(&shadow.state);
        lit = true;
        drawBody(nullptr, info.clientEntity);
    }
    if (lit) services_->direct->setFlashlight(nullptr);
    for (const ShadowCaster& shadow : shadows)
        if (shadow.material) drawBody(shadow.material, shadow.proxyData);
    drawDecals(kPassLitDecals);
    return true;
}

void StudioRenderFront::drawDebugShapes(const DrawModelInfo& info, const BoneMatrix* bones, int numBones, int mode) {
    MdlView mdl;
    if (!openHeader(info.studioHdr, &mdl)) return;
    std::vector<DebugQuad> quads;
    if (mode == kDrawEntitiesBones) buildBoneQuads(mdl, bones, numBones, &quads);
    else buildHitboxQuads(mdl, info.hitboxSet, bones, numBones, &quads);
    if (!quads.empty()) services_->direct->drawQuads(mode == kDrawEntitiesBones ? DebugMaterial::Bones : DebugMaterial::SolidHulls, quads.data(), quads.size());
}

void StudioRenderFront::DrawModel(DrawModelResults* results, const DrawModelInfo& info, Matrix3x4* boneToWorld, float* flexWeights,
                                  float* flexDelayedWeights, const Vec3& modelOrigin, int flags) {
    if (results) *results = DrawModelResults{};
    StudioHardwareData* hardware = static_cast<StudioHardwareData*>(info.hardwareData);
    if (!attached() || !info.studioHdr || !hardware || hardware->numLods == 0 || !hardware->lods || !boneToWorld) return;
    expectDraw(hardwareModelOf(hardware));
    const MdlHeader& header = *static_cast<const MdlHeader*>(info.studioHdr);
    const BoneMatrix* bones = asBones(boneToWorld);
    // Whoever locks a block draws from it once and writes nothing to it afterwards: the engine (0x107910, 0x103E80 with 0x104450) and the
    // client (0x1A0E50, 0x21ECA0, 0x53AF2C). Taken now, as a proxy of this draw may lock others; a second draw from the block copies it.
    const uint64_t bonesLentAt = std::exchange(lockedBones_, {}).lentTo(boneToWorld, nullptr, header.numBones);
    const uint64_t flexesLentAt = std::exchange(lockedFlexes_, {}).lentTo(flexWeights, flexDelayedWeights, header.numFlexDesc);

    if (drawDirect(info, bones, header.numBones, flags, false)) return;
    // Stock writes the LOD it used back into the caller's info and its results. It draws every model it is given, so one that is left
    // out here reports the LOD its draw would have used.
    const auto reportLod = [&](const DrawResults& used) {
        const_cast<DrawModelInfo&>(info).lod = used.lodUsed;
        if (results) {
            results->lodUsed = used.lodUsed;
            std::memcpy(&results->lodMetricBits, &used.lodMetric, sizeof(float));
        }
    };
    if (!(flags & (kDrawShadowPassMask | kDrawGenerateStats | kDrawWireframe)) &&
        services_->front->culls() && entityHiddenByOccluders(info, bones, (flags & kDrawNoFlexes) ? nullptr : flexWeights, flexDelayedWeights)) {
        DrawArgs hidden = argsFor(info, hardware, bones, header.numBones, flags, passesFor(info, flags));
        hidden.origin[0] = modelOrigin.x;
        hidden.origin[1] = modelOrigin.y;
        hidden.origin[2] = modelOrigin.z;
        DrawResults passed;
        drawer_->passUndrawn(context_.current(), hidden, &passed);
        reportLod(passed);
        return;
    }

    // STUDIORENDER_GENERATE_STATS draws the model with the statistics material instead of its own, STUDIORENDER_DRAW_WIREFRAME with the
    // wireframe material (the z-buffered one when the configuration asks for it) unless a material is forced already.
    OverrideState savedOverrides;
    const bool stats = (flags & kDrawGenerateStats) != 0;
    const bool wireframe = (flags & kDrawWireframe) != 0 && !stats && !context_.current().overrides.forced;
    if (stats || wireframe) {
        savedOverrides = context_.current().overrides;
        const uint32_t configFlags = context_.current().config.flags;
        const DebugMaterial which = stats ? DebugMaterial::ModelStats : (configFlags & kConfigZBufferedWireframe) ? DebugMaterial::WireframeZBuffered : DebugMaterial::Wireframe;
        if (void* material = services_->direct->debugMaterial(which)) {
            OverrideState& overrides = context_.editOverrides();
            overrides.forced = material;
            overrides.forcedType = OverrideType::Normal;
            overrides.resetByIndex();
        }
    }
    // The render thread waits for every reserved slot in order: the batch still open must be queued before waiting for it.
    const bool accurateTime = (flags & kDrawAccurateTime) != 0;
    if (accurateTime) {
        drawer_->flush();
        services_->direct->flush();
    }
    const uint64_t startTicks = accurateTime ? __rdtsc() : 0;

    DrawArgs args = argsFor(info, hardware, bones, header.numBones, flags, passesFor(info, flags));
    // A LOD of kLodComputed is chosen from the size of the model at this point, as stock does.
    args.origin[0] = modelOrigin.x;
    args.origin[1] = modelOrigin.y;
    args.origin[2] = modelOrigin.z;
    args.modulates = !stats && !wireframe;
    args.bonesLentAt = bonesLentAt;
    if (flexWeights && !(flags & kDrawNoFlexes)) {
        args.flexWeights = flexWeights;
        args.flexDelayedWeights = flexDelayedWeights;
        args.numFlexWeights = header.numFlexDesc;
        args.flexesLentAt = flexesLentAt;
    }
    DrawResults drawn;
    drawer_->drawModel(context_, args, &drawn);
    flushUnframedDraws();

    if (accurateTime) {
        drawer_->flush();
        services_->direct->flush();
        if (results) results->renderTime = __rdtsc() - startTicks;
    }
    if (stats || wireframe) context_.editOverrides() = savedOverrides;
    reportLod(drawn);
}

void StudioRenderFront::drawStaticProp(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags, uint32_t passes, bool mayBeHidden, bool runsProxies) {
    StudioHardwareData* hardware = static_cast<StudioHardwareData*>(info.hardwareData);
    if (!attached() || !info.studioHdr || !hardware || hardware->numLods == 0 || !hardware->lods) return;
    DrawModelInfo& mutableInfo = const_cast<DrawModelInfo&>(info);
    if (mutableInfo.lod < hardware->rootLod) mutableInfo.lod = hardware->rootLod;

    // Lit from the material system's context as it stands, as DrawModel (studiorender.dll 0x146F3); DrawModelInfo's own light is for the decals.
    DrawArgs args = argsFor(info, hardware, asBones(&modelToWorld), 1, flags, passes);
    const bool farView = services_->farView && services_->farView();
    args.runsProxies = runsProxies;
    args.rigid = true;
    // What is left out below still leaves its modulation in the materials, and their proxies are called.
    const auto passBy = [&](uint32_t leftOut) {
        if (leftOut == 0) return;
        args.passes = leftOut;
        args.lod = info.lod;
        drawer_->passUndrawn(context_.current(), args, nullptr);
    };
    const auto leaveOut = [&] { passBy(passes); };
    if (farView && !placeFarProp(info, modelToWorld, &args.passes, &args.lod)) return leaveOut();
    if (mayBeHidden && !(flags & kDrawShadowPassMask) && services_->front->culls() && hiddenByOccluders(info.hardwareData, modelToWorld, args.passes)) return leaveOut();
    PropPicture picture;
    const bool mayBePicture = farView && args.passes == kPassModel && services_->front->drawsPictures() && pictureOf(info, modelToWorld, flags, &picture);
    if (mayBePicture && services_->front->drawPropPicture(picture)) return leaveOut();
    args.groupable = true;
    drawer_->drawModel(context_, args, nullptr);
    if (mayBePicture) services_->front->endPropPicture();
    passBy(passes & ~args.passes);
    flushUnframedDraws();
}

// gfx_far_impostors (docs/impostors.md): the prop as the front needs it to draw it as a picture; false for a draw that is not a
// plain one of the prop itself.
bool StudioRenderFront::pictureOf(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags, PropPicture* picture) const {
    constexpr int kPlainFlags = kDrawOpaqueOnly | kDrawNoFlexes | kDrawStaticLighting | kDrawNoShadows;
    const ContextBlock& block = context_.current();
    const OverrideState& overrides = block.overrides;
    if ((flags & ~kPlainFlags) || block.alpha != 1.0f || overrides.global || overrides.forced || overrides.forcedType != OverrideType::Normal) return false;
    if (std::any_of(std::begin(overrides.byIndex), std::end(overrides.byIndex), [](const void* material) { return material != nullptr; })) return false;

    const MdlHeader& header = *static_cast<const MdlHeader*>(info.studioHdr);
    const RenderBox box = renderBox(header);
    const Vec3 low = {std::min(box.low.x, header.hullMin.x), std::min(box.low.y, header.hullMin.y), std::min(box.low.z, header.hullMin.z)};
    const Vec3 high = {std::max(box.high.x, header.hullMax.x), std::max(box.high.y, header.hullMax.y), std::max(box.high.z, header.hullMax.z)};
    std::memcpy(picture->boxMin, &low, sizeof low);
    std::memcpy(picture->boxMax, &high, sizeof high);
    std::memcpy(picture->modelToWorld, &modelToWorld, sizeof picture->modelToWorld);

    uint64_t identity = hashBytes(&modelToWorld, sizeof modelToWorld, reinterpret_cast<uintptr_t>(info.hardwareData));
    const int32_t shown[] = {header.checksum, info.skin, info.body, flags};
    picture->identity = hashBytes(shown, sizeof shown, identity);

    const LightingState& lighting = context_.lighting();
    uint64_t appearance = hashBytes(block.color, sizeof block.color, 0);
    appearance = hashBytes(lighting.ambientCube, sizeof lighting.ambientCube, appearance);
    appearance = hashBytes(lighting.lights, static_cast<size_t>(lighting.lightCount) * sizeof(LightDesc), appearance);
    if (const auto* colors = static_cast<const ColorMeshInfo*>(info.colorMeshes)) {
        const uint64_t stream[] = {reinterpret_cast<uintptr_t>(colors->mesh), static_cast<uint64_t>(colors->vertexOffsetInBytes)};
        appearance = hashBytes(stream, sizeof stream, appearance);
    }
    picture->appearance = appearance;
    return true;
}

// gfx_view_distance: false for a prop that covers less than a pixel in the current view; under kFarDetailPixels its decal and
// shadow passes are taken out of `*passes` (false when nothing is left); otherwise `*lod` is raised to the far LOD (lod.h). The
// model, its decals and its shadows all come here with the same prop and view, so they agree on the LOD.
bool StudioRenderFront::placeFarProp(const DrawModelInfo& info, const Matrix3x4& modelToWorld, uint32_t* passes, int* lod) const {
    const float origin[3] = {modelToWorld[0][3], modelToWorld[1][3], modelToWorld[2][3]};
    const float unitSphereSize = services_->front->pixelWidthOfSphere(origin, 0.5f);
    const float radius = boundingRadius(*static_cast<const MdlHeader*>(info.studioHdr)) * largestScale(modelToWorld);
    if (coversLessThanOnePixel(unitSphereSize, radius)) return false;
    if (coversLessThan(unitSphereSize, radius, kFarDetailPixels)) *passes &= kPassModel;
    if (*passes == 0) return false;
    *lod = farModelLod(*static_cast<const StudioHardwareData*>(info.hardwareData), *lod, unitSphereSize);
    return true;
}

// shaderapi_occluded_props and shaderapi_software_occlusion (docs/hiz-occlusion.md, docs/software-occlusion.md): the prop lies
// behind the world in the main view. Its model, decal and shadow calls all come here; only the model's is counted. The box tested
// is the mesh's own: a workshop model's view box and hull may both be too small for it.
bool StudioRenderFront::hiddenByOccluders(const void* hardwareData, const Matrix3x4& modelToWorld, uint32_t passes) const {
    HardwareModel* model = hardwareModelOf(const_cast<StudioHardwareData*>(static_cast<const StudioHardwareData*>(hardwareData)));
    if (!model || model->numBones > 1 || model->meshHigh.x < model->meshLow.x) return false;    // the call has one matrix only
    const float low[3] = {model->meshLow.x, model->meshLow.y, model->meshLow.z}, high[3] = {model->meshHigh.x, model->meshHigh.y, model->meshHigh.z};
    return services_->front->staticPropHidden(low, high, modelToWorld, (passes & kPassModel) ? RenderFront::BoxOf::Prop : RenderFront::BoxOf::PropDetails) && !staticPropDrawsPastDepth(model);
}

// The same test for an animated model (an entity): only the world occludes, and the world does not move, so a moving entity is
// tested where it is now, by the box of its bones (bone_box.h). A vertex is a blend of where each of its bones puts it, and a
// bone puts it within its reach (measured when the model was built, model_data.h) of the bone's origin, so the box round those
// spheres holds the model in any pose: collapsed or stretched bones, jiggle bones, a view box that is empty or too small. Bones
// that move no vertex may hold anything. The model's decals and shadows lie on the same vertices; a model attached to it (a
// weapon, a hat) is a call of its own.
bool StudioRenderFront::entityHiddenByOccluders(const DrawModelInfo& info, const BoneMatrix* bones, const float* flexWeights, const float* flexDelayedWeights) const {
    const HardwareModel* model = hardwareModelOf(static_cast<StudioHardwareData*>(info.hardwareData));
    if (!model) return false;
    float flex = 0.0f;
    if (flexWeights) {
        flex = 1.0f;    // a flex with a ramp is at full weight between its targets, whatever the controller's
        const auto count = static_cast<size_t>(std::max(static_cast<const MdlHeader*>(info.studioHdr)->numFlexDesc, 0));
        flex = largestMagnitude({flexWeights, count}, flex);
        if (flexDelayedWeights) flex = largestMagnitude({flexDelayedWeights, count}, flex);
    }
    BoneBox box;
    if (!boxOfBones(bones, model->boneReach, model->boneFlexReach, flex, &box)) return false;
    static const float identity[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    return services_->front->staticPropHidden(box.low, box.high, identity, RenderFront::BoxOf::Entity) && !drawsPastDepth(*model);
}

// Whether one of the materials the model can be drawn with now shows where the model is hidden, whichever body and skin are asked for.
bool StudioRenderFront::drawsPastDepth(const HardwareModel& model) const {
    const auto shows = [&](void* material) { return material && services_->front->drawsPastDepth(material); };
    return overridesDrawPastDepth() ||
           (!context_.current().overrides.hidesModelMaterials() && std::any_of(model.materials.begin(), model.materials.end(), shows));
}

bool StudioRenderFront::overridesDrawPastDepth() const {
    const auto shows = [&](void* material) { return material && services_->front->drawsPastDepth(material); };
    const OverrideState& overrides = context_.current().overrides;
    return shows(overrides.forced) || std::any_of(std::begin(overrides.byIndex), std::end(overrides.byIndex), shows);
}

// The same for a static prop, with the model's own materials asked once per frame: a view hides hundreds of props of a few dozen models.
// Entities ask every time, as Lua may change a material around a single draw.
bool StudioRenderFront::staticPropDrawsPastDepth(HardwareModel* model) const {
    if (overridesDrawPastDepth()) return true;
    if (context_.current().overrides.hidesModelMaterials()) return false;
    const uint64_t frame = services_->front->recordingFrame();
    if (model->pastDepthFrame != frame) {
        model->pastDepthFrame = frame;
        model->pastDepth = std::any_of(model->materials.begin(), model->materials.end(),
                                       [&](void* material) { return material && services_->front->drawsPastDepth(material); });
    }
    return model->pastDepth;
}

void StudioRenderFront::DrawModelStaticProp(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags) {
    const auto* hardware = static_cast<const StudioHardwareData*>(info.hardwareData);
    if (attached() && info.studioHdr && hardware && hardware->numLods && hardware->lods && drawDirect(info, asBones(&modelToWorld), 1, flags, true)) return;
    drawStaticProp(info, modelToWorld, flags, passesFor(info, flags));
}

bool StudioRenderFront::propHidden(const void* hardwareData, const Matrix3x4& modelToWorld) const {
    return services_->front->culls() && hiddenByOccluders(hardwareData, modelToWorld, kPassModel);
}

void StudioRenderFront::drawVisibleProp(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags) {
    drawStaticProp(info, modelToWorld, flags, passesFor(info, flags), services_->front->hidesLate());
}

bool StudioRenderFront::overridden() const {
    const OverrideState& overrides = context_.current().overrides;
    return renderMeshCount_ > 0 || overrides.forced || overrides.global || overrides.forcedType != OverrideType::Normal ||
           std::any_of(std::begin(overrides.byIndex), std::end(overrides.byIndex), [](const void* material) { return material != nullptr; });
}

PropPass::Proxies StudioRenderFront::propProxies(const void* hardwareData) const {
    HardwareModel* model = hardwareModelOf(const_cast<StudioHardwareData*>(static_cast<const StudioHardwareData*>(hardwareData)));
    if (!model) return PropPass::Proxies::None;
    // Taken before the materials are asked: a change that comes in between is then seen by the next question.
    const uint32_t changes = proxyChanges_ ? proxyChanges_->load(std::memory_order_acquire) : 0;
    if (changes == 0 || model->proxiesAt != changes) {
        RenderFront::ProxyUse most = RenderFront::ProxyUse::None;
        for (void* material : model->materials)
            if (material) most = (std::max)(most, services_->front->proxyUse(material));
        model->proxies = most;
        model->proxiesAt = changes;
    }
    switch (model->proxies) {
        case RenderFront::ProxyUse::None: return PropPass::Proxies::None;
        case RenderFront::ProxyUse::Repeatable: return PropPass::Proxies::Repeatable;
        default: return PropPass::Proxies::Counted;
    }
}

bool StudioRenderFront::propHoldsWhite(const void* hardwareData, int skin) const {
    const HardwareModel* model = hardwareModelOf(const_cast<StudioHardwareData*>(static_cast<const StudioHardwareData*>(hardwareData)));
    if (!model) return true;
    static constexpr float kWhite[3] = {1.0f, 1.0f, 1.0f};
    const auto holds = [&](void* material) { return !material || services_->front->holdsDrawState(material, kWhite, 1.0f); };
    if (std::all_of(model->materials.begin(), model->materials.end(), holds)) return true;
    // Some other skin's material may never be drawn.
    for (const LodGeometry& lod : model->lodGeometry)
        for (const HwGroup& group : lod.groups) {
            const int texture = model->body.textureOf(skin, group.textureSlot);
            if (static_cast<size_t>(texture) < model->materials.size() && !holds(model->materials[static_cast<size_t>(texture)])) return false;
        }
    return true;
}

void StudioRenderFront::passPropBy(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags) {
    auto* hardware = static_cast<StudioHardwareData*>(info.hardwareData);
    if (!attached() || !hardware) return;
    DrawArgs args = argsFor(info, hardware, asBones(&modelToWorld), 1, flags, passesFor(info, flags));
    args.leavesBound = false;
    drawer_->passUndrawn(context_.current(), args, nullptr);
}

void StudioRenderFront::DrawStaticPropDecals(const DrawModelInfo& info, const Matrix3x4& modelToWorld) {
    if (info.decals) drawStaticProp(info, modelToWorld, 0, kPassDecals);
}

void StudioRenderFront::DrawStaticPropShadows(const DrawModelInfo& info, const Matrix3x4& modelToWorld, int flags) {
    if (!shadows_.empty() && !(flags & kDrawNoShadows)) drawStaticProp(info, modelToWorld, flags, kPassShadows);
}

// Stock binds each mesh once for all instances (0x5C240), so the proxies run for the first alone.
void StudioRenderFront::DrawModelArray(const DrawModelInfo& info, int arrayCount, ModelArrayInstance* instances, int instanceStride, int flags) {
    // Stock (0x5C240) binds each mesh once for all instances and leaves the translucent ones out.
    flags = (flags & ~kDrawTranslucentOnly) | kDrawOpaqueOnly;
    const char* instance = reinterpret_cast<const char*>(instances);
    for (int i = 0; i < arrayCount; ++i, instance += instanceStride)
        drawStaticProp(info, reinterpret_cast<const ModelArrayInstance*>(instance)->modelToWorld, flags, kPassModel, true, i == 0);
}

void StudioRenderFront::ForcedMaterialOverride(Material* material, OverrideType type) { context_.editOverrides().forceOverride(material, type); }
void StudioRenderFront::SetModelMaterialOverride(Material* material) { context_.editOverrides().setGlobal(material); }
void StudioRenderFront::ForcedMaterialOverrideByIndex(int index, Material* material, bool flag) {
    context_.editOverrides().setByIndex(index, material, flag ? OverrideType::BuildShadows : OverrideType::Normal);
}
void StudioRenderFront::ResetMaterialOverridesByIndex() { context_.editOverrides().resetByIndex(); }

void StudioRenderFront::SetRenderMeshCount(int count) { renderMeshCount_ = std::clamp(count, 0, kMaxRenderMeshes); }

void StudioRenderFront::SetRenderMesh(int index, Mesh* mesh, Material* material, const Matrix4x4& matrix) {
    RenderMesh& slot = renderMeshes_[std::clamp(index, 0, kMaxRenderMeshes - 1)];
    slot.mesh = mesh;
    slot.material = material;
    slot.matrix = matrix;
}

DecalHandle StudioRenderFront::CreateDecalList(StudioHardwareData* hardwareData) {
    HardwareModel* model = hardwareData ? hardwareModelOf(hardwareData) : nullptr;
    if (!model) return nullptr;
    auto list = std::make_shared<DecalList>(model);
    void* handle = list.get();
    decalLists_.emplace(handle, std::move(list));
    return handle;
}

void StudioRenderFront::DestroyDecalList(DecalHandle handle) {
    const auto found = decalLists_.find(handle);
    if (found == decalLists_.end()) return;
    decals_.forget(*found->second);
    decalLists_.erase(found);
}

bool StudioRenderFront::ensureDecalGeometry(HardwareModel& model, const void* studioHdr) {
    if (model.decals) return true;
    PrepareInputs inputs;
    if (!attached() || !services_->files->inputs(studioHdr, optimizedDataOf(model), model.optimizedData.size(), &inputs)) return false;
    inputs.options.keepDecalGeometry = true;
    inputs.options.hardwareBones = services_->hardwareBones;
    MdlView mdl;
    VvdView vvd;
    VtxView vtx;
    std::string error;
    ModelData data;
    if (!openFiles(inputs, &mdl, &vvd, &vtx, &error) || !prepareModel(mdl, vvd, vtx, inputs.options, &data, &error)) {
        report("decals: the model could not be read again: " + error);
        return false;
    }
    model.decals = buildDecalGeometry(data, model, {static_cast<uint32_t>(mdl.header().flags), mdl.header().numFlexDesc});
    return true;
}

bool StudioRenderFront::ensureTriangleGeometry(HardwareModel& model, const void* studioHdr) {
    if (model.triangles) return true;
    PrepareInputs inputs;
    if (!attached() || !services_->files->inputs(studioHdr, optimizedDataOf(model), model.optimizedData.size(), &inputs)) return false;
    MdlView mdl;
    VvdView vvd;
    VtxView vtx;
    std::string error;
    auto geometry = std::make_shared<TriangleGeometry>();
    if (!openFiles(inputs, &mdl, &vvd, &vtx, &error) || !buildTriangleGeometry(mdl, vvd, vtx, geometry.get(), &error)) {
        report("GetTriangles: the model could not be read: " + error);
        return false;
    }
    model.triangles = std::move(geometry);
    return true;
}

void StudioRenderFront::AddDecal(DecalHandle handle, void* studioHdr, Matrix3x4* boneToWorld, const void* ray, const Vec3& decalUp,
                                 Material* decalMaterial, float radius, int body, bool noPokethru, int maxLodToDecal, float scaleX, float scaleY) {
    const std::shared_ptr<DecalList> list = decalListOf(handle);
    HardwareModel* model = list ? list->model() : nullptr;   // gone when the model was unloaded under the list
    if (!model || !boneToWorld || !ray || !ensureDecalGeometry(*model, studioHdr)) return;
    // Ray_t keeps its start and delta as two 16-byte aligned vectors at its beginning (the SDK x64 layout).
    const float* rayVectors = static_cast<const float*>(ray);
    DecalOp op;
    op.rayStart = {rayVectors[0], rayVectors[1], rayVectors[2]};
    op.rayDelta = {rayVectors[4], rayVectors[5], rayVectors[6]};
    op.up = decalUp;
    op.material = decalMaterial;
    if (decalMaterial && services_->decalMaterials) {
        if (void* replacement = services_->decalMaterials->modelMaterialOf(decalMaterial)) op.material = static_cast<Material*>(replacement);
    }
    op.radius = radius;
    op.body = body;
    op.noPokethru = noPokethru;
    op.maxLod = maxLodToDecal;
    op.scaleX = scaleX;
    op.scaleY = scaleY;
    // Stock converts every bone to pose-to-world first (0x1800052EA): the decal is projected onto the vertices as they are stored.
    std::vector<BoneMatrix> posed(asBones(boneToWorld), asBones(boneToWorld) + model->numBones);
    const size_t posedCount = (std::min)(model->bonePoses.size(), posed.size());
    computePoseToWorld({model->bonePoses.data(), posedCount}, kBoneUsedByAnything, asBones(boneToWorld), posed.data());
    op.bones = posed.data();
    op.numBones = model->numBones;
    decals_.add(*list, op, context_.current().config.maxDecalsPerModel);
}

void StudioRenderFront::ComputeLighting(const Vec3* ambient, int lightCount, LightDesc* lights, const Vec3& point, const Vec3& normal, Vec3& lighting) {
    lighting = context_.current().config.fullbright ? Vec3{1, 1, 1} : computeLighting(ambient, lightCount, lights, point, normal);
}

void StudioRenderFront::ComputeLightingConstDirectional(const Vec3* ambient, int lightCount, LightDesc* lights, const Vec3& point, const Vec3& normal,
                                                        Vec3& lighting, float directionalAmount) {
    lighting = context_.current().config.fullbright ? Vec3{1, 1, 1} : computeLightingConstDirectional(ambient, lightCount, lights, point, normal, directionalAmount);
}

void StudioRenderFront::AddShadow(Material* material, ProxyData proxyData, FlashlightState* flashlightState, Matrix4x4* worldToTexture, Texture* flashlightDepthTexture) {
    ShadowCaster caster;
    caster.material = material;
    caster.proxyData = proxyData;
    caster.state.hasFlashlightState = flashlightState != nullptr;
    if (flashlightState) std::memcpy(caster.state.flashlightState, flashlightState, sizeof caster.state.flashlightState);
    caster.state.depthTexture = flashlightDepthTexture;
    if (worldToTexture) std::memcpy(caster.state.worldToTexture, worldToTexture, sizeof caster.state.worldToTexture);
    shadows_.push_back(caster);
}

void StudioRenderFront::ClearAllShadows() { shadows_.clear(); }

int StudioRenderFront::ComputeModelLod(StudioHardwareData* hardwareData, float unitSphereSize, float* metric) {
    return computeModelLod(*hardwareData, unitSphereSize, metric);
}

void StudioRenderFront::GetPerfStats(DrawModelResults* results, const DrawModelInfo& info, UtlBuffer*) const {
    *results = DrawModelResults{};
    StudioHardwareData* hardware = static_cast<StudioHardwareData*>(info.hardwareData);
    HardwareModel* model = hardware ? hardwareModelOf(hardware) : nullptr;
    if (!model || hardware->numLods == 0) return;
    const int lod = std::clamp(info.lod, hardware->rootLod, hardware->numLods - 1);
    const LodGeometry& geometry = model->lodGeometry[static_cast<size_t>(lod)];
    for (const HwGroup& group : geometry.groups) {
        results->actualTriCount += static_cast<int32_t>(group.triangleCount);
        results->numBatches += static_cast<int32_t>(group.numRanges);
    }
    results->numHardwareBones = model->numBones;
    results->lodUsed = lod;
    results->numMaterials = static_cast<int32_t>(model->materials.size());
}

void StudioRenderFront::GetTriangles(const DrawModelInfo& info, Matrix3x4* boneToWorld, GetTrianglesOutput& out) {
    if (!triangleMemory_.attach()) return;
    StudioHardwareData* hardware = static_cast<StudioHardwareData*>(info.hardwareData);
    // The callers (util.GetModelMeshes, client EF8E0 and server 16F9EA) pass on what GetHardwareData answered. With the game's own
    // loading that is null only for a model without a mesh, so one that is on its way is waited for.
    if (!hardware && info.studioHdr && services_) hardware = services_->files->finishHardwareData(info.studioHdr);
    HardwareModel* model = hardware && info.studioHdr && hardware->numLods > 0 ? hardwareModelOf(hardware) : nullptr;
    MdlView mdl;
    if (!model || !boneToWorld || !openHeader(info.studioHdr, &mdl) || !ensureTriangleGeometry(*model, info.studioHdr)) {
        releaseTriangles(&out, triangleMemory_);
        return;
    }
    const TrianglesQuery query = {hardware->rootLod, hardware->numLods, info.lod, info.body, info.skin};
    if (!getTriangles(*model, *model->triangles, query, asBones(boneToWorld), triangleMemory_, &out)) report("GetTriangles: the caller's vectors could not be grown");
}

int StudioRenderFront::GetMaterialList(void* studioHdr, int count, Material** materials) {
    MdlView mdl;
    if (!attached() || !studioHdr || !openHeader(studioHdr, &mdl)) return 0;
    const int available = std::min(count, mdl.header().numTextures);
    for (int i = 0; i < available; ++i) materials[i] = static_cast<Material*>(locateMaterial(mdl, *services_->materials, i, true));
    return available;
}

// Stock 0x180062640: the materials come from the loaded model's own table (IMDLCache::GetHardwareData), never from a search by name.
// The engine asks once per entity and frame for every model with a material proxy, so nothing here searches the material system.
// The data cache loads a model's hardware data again when it was evicted, as stock's does. A model without hardware data answers 0.
// While the data is on its way the materials are those the finished model will hold: the engine binds the listed materials and runs
// their proxies, which must not start later than in stock.
// Each material is listed once; the list stops at `count`.
int StudioRenderFront::GetMaterialListFromBodyAndSkin(MdlHandle studio, int skin, int body, int count, Material** materials) {
    MdlView mdl;
    if (!attached() || count <= 0 || !materials) return 0;
    StudioHardwareData* hardware = services_->files->hardwareData(studio);
    const HardwareModel* loaded = hardware ? hardwareModelOf(hardware) : nullptr;
    if (!loaded && !services_->files->loadingHardwareData(studio)) return 0;
    const void* header = services_->files->studioHeader(studio);
    if (!header || !openHeader(header, &mdl)) return 0;
    PendingMaterials* const pending = loaded ? nullptr : &pendingMaterialsOf(studio, header, mdl.header().numTextures);
    const size_t numTextures = loaded ? loaded->materials.size() : pending->materials.size();
    const int family = skin >= 0 && skin < mdl.header().numSkinFamilies ? skin : 0;
    const int16_t* row = mdl.skinFamily(family);
    int listed = 0;
    for (int part = 0; row && part < mdl.header().numBodyParts; ++part) {
        const MdlBodyPart* bodyPart = mdl.bodyPart(part);
        if (!bodyPart || bodyPart->numModels <= 0) continue;
        const int chosen = (body / (bodyPart->base > 0 ? bodyPart->base : 1)) % bodyPart->numModels;
        const MdlModel* model = mdl.model(*bodyPart, chosen < 0 ? 0 : chosen);
        for (int m = 0; model && m < model->numMeshes; ++m) {
            const MdlMesh* mesh = mdl.mesh(*model, m);
            if (!mesh || mesh->material < 0 || mesh->material >= mdl.header().numSkinRef) continue;
            const int texture = row[mesh->material];
            if (texture < 0 || static_cast<size_t>(texture) >= numTextures) continue;
            Material* material = static_cast<Material*>(loaded ? loaded->materials[static_cast<size_t>(texture)] : pendingMaterial(*pending, mdl, texture));
            if (std::find(materials, materials + listed, material) != materials + listed) continue;
            materials[listed++] = material;
            if (listed == count) return listed;
        }
    }
    return listed;
}

StudioRenderFront::PendingMaterials& StudioRenderFront::pendingMaterialsOf(MdlHandle handle, const void* studioHdr, int numTextures) {
    PendingMaterials& pending = pendingMaterials_[handle];
    if (pending.studioHdr != studioHdr) {   // the first time, or the header was read again
        releaseMaterials(pending);
        pending.studioHdr = studioHdr;
        pending.materials.assign(static_cast<size_t>(std::max(numTextures, 0)), std::nullopt);
    }
    return pending;
}

void* StudioRenderFront::pendingMaterial(PendingMaterials& pending, const MdlView& mdl, int texture) {
    std::optional<void*>& material = pending.materials[static_cast<size_t>(texture)];
    if (!material) {
        material = locateMaterial(mdl, *services_->materials, texture, false);   // the build complains
        if (*material) services_->materials->retain(*material);
    }
    return *material;
}

void StudioRenderFront::releaseMaterials(PendingMaterials& pending) {
    for (const std::optional<void*>& material : pending.materials)
        if (material && *material) services_->materials->release(*material);
    pending.materials.clear();
}

// Lets go of the materials of models whose mesh is here or was given up.
void StudioRenderFront::releaseArrivedMaterials(bool all) {
    for (auto it = pendingMaterials_.begin(); it != pendingMaterials_.end();) {
        if (!all && services_->files->loadingHardwareData(it->first)) {
            ++it;
            continue;
        }
        releaseMaterials(it->second);
        it = pendingMaterials_.erase(it);
    }
}

}   // namespace sr
