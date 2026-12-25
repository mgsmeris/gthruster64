#include "draw_request.h"

#include "eyes.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <memory_resource>
#include <new>

namespace sr {

namespace {

template <class T>
T* arenaArray(RenderFront& front, size_t count) {
    return count ? static_cast<T*>(front.allocFrameData(sizeof(T) * count, alignof(T) < 16 ? 16 : alignof(T))) : nullptr;
}

template <class T>
T* copyToArena(RenderFront& front, const T* source, size_t count) {
    T* copy = arenaArray<T>(front, count);
    if (count) std::memcpy(copy, source, sizeof(T) * count);
    return copy;
}

// The matrices the draw's vertices are moved by. Stock DrawModel converts the bones the LOD's vertices use and leaves the others as an
// earlier draw set them; here those keep the engine's matrix.
const BoneMatrix* posedBones(RenderFront& front, const HardwareModel& model, const BoneMatrix* boneToWorld, int numBones, int lod) {
    if (model.bonePoses.empty() || numBones <= 0) return boneToWorld;
    BoneMatrix* posed = arenaArray<BoneMatrix>(front, static_cast<size_t>(numBones));
    std::memcpy(posed, boneToWorld, sizeof(BoneMatrix) * static_cast<size_t>(numBones));
    const size_t count = (std::min)(model.bonePoses.size(), static_cast<size_t>(numBones));
    computePoseToWorld({model.bonePoses.data(), count}, kBoneUsedByVertexLod0 << lod, boneToWorld, posed);
    return posed;
}

// Which bone map the sub-stream currently holds: none set yet means the identity.
constexpr uint32_t kIdentityMap = 0xFFFFFFFFu;
constexpr int kDecalBoneWeights = 3;           // decal vertices carry up to three bones

// What the sub-stream's bone state is, so a range sets the map and weight count only when they change.
struct MeshCursor {
    uint32_t map = kIdentityMap;
    int weights = -1;
};

void recordGroupMorph(const DrawRequest& request, const LodGeometry& geometry, const HwGroup& group, uint32_t groupIndex, GeometryHandle handle, SubStream& stream) {
    const FlexWeights weights{{request.flexWeights, static_cast<size_t>(request.numFlexWeights)}, {request.flexDelayedWeights, static_cast<size_t>(request.numFlexWeights)}};
    const FlexDelta* deltas = geometry.flexDeltas.data() + group.firstFlexDelta;
    uint32_t i = 0;
    while (i < group.numFlexDeltas) {
        const uint16_t record = deltas[i].record;
        while (i < group.numFlexDeltas && deltas[i].record == record) ++i;
        const FlexActivation activation = activateFlex(request.model->flexRecords[record], weights);
        if (!activation.active) continue;
        const float values[4] = {activation.weight, activation.delayedWeight, activation.pairWeight, activation.pairDelayedWeight};
        stream.morphWeights(handle, groupIndex, values, record);
    }
}

void setIdentityMap(SubStream& stream, MeshCursor* cursor) {
    if (cursor->map == kIdentityMap) return;
    cursor->map = kIdentityMap;
    stream.setBoneMap(nullptr, 0);
}

// The bone matrix an eyeball follows: its own bone, or the first when the file names none the draw has.
const BoneMatrix& eyeBone(const DrawRequest& request, const MdlEyeball& eyeball) {
    return request.bones[eyeball.bone >= 0 && eyeball.bone < request.numBones ? eyeball.bone : 0];
}

// The eye's iris projection and glint, before the group that draws the eye (docs 3.5).
void recordEyeParams(const DrawRequest& request, const HwGroup& group, SubStream& stream) {
    if (group.eyeball < 0 || request.numBones == 0) return;
    const MdlEyeball& eyeball = request.model->eyes[static_cast<size_t>(group.eyeball)].record;
    stream.setEyeParams(computeEyeParams(eyeball, eyeBone(request, eyeball), request.context->view.eyeTarget, request.context->config));
    if (request.eyeGlints && request.eyeGlints[group.eyeball].texture) stream.setGlint(request.eyeGlints[group.eyeball]);
}

// The model's meshes, in draw order. In a shadow pass the pass's own material is bound by the caller and the meshes' binds are skipped.
void recordMeshes(const DrawRequest& request, SubStream& stream, MeshCursor* cursor, bool shadowPass) {
    const HardwareModel& model = *request.model;
    const LodGeometry& geometry = model.lodGeometry[static_cast<size_t>(request.lod)];
    const bool skinned = model.numBones > 1;
    for (int b = 0; b < request.numBinds; ++b) {
        if (!request.binds[b]) continue;
        if (!shadowPass) stream.bind(request.binds[b]);
        const MeshSpan& span = geometry.meshes[request.meshIds[b]];
        for (uint32_t g = span.firstGroup; g < span.firstGroup + span.numGroups; ++g) {
            const HwGroup& group = geometry.groups[g];
            const GeometryHandle handle = geometry.geometries[group.geometry];
            if (request.colorStreams && !shadowPass) {
                const ColorStream& colors = request.colorStreams[g];
                stream.setColorStream(colors.mesh ? &colors : nullptr);
            }
            if (!shadowPass) recordEyeParams(request, group, stream);
            // Also in the depth passes: the stream keeps only the last group's weights, which would flex that group alone.
            if (request.flexWeights && (group.flags & kGroupFlexed) && group.numFlexDeltas) recordGroupMorph(request, geometry, group, g, handle, stream);
            for (uint32_t r = 0; r < group.numRanges; ++r) {
                const HwRange& range = geometry.ranges[group.firstRange + r];
                if (skinned) {
                    if (range.weightClass != cursor->weights) {
                        cursor->weights = range.weightClass;
                        stream.setNumBoneWeights(cursor->weights);
                    }
                    const BonePalette* palette = range.palette == kNoPalette ? nullptr : &model.palettes[range.palette];
                    const uint32_t wanted = !palette || palette->identity ? kIdentityMap : range.palette;
                    if (wanted != cursor->map) {
                        cursor->map = wanted;
                        if (wanted == kIdentityMap) stream.setBoneMap(nullptr, 0);
                        else stream.setBoneMap(palette->bones.data(), static_cast<int>(palette->bones.size()));
                    }
                }
                stream.drawGeometry(handle, range.baseVertex, range.firstIndex, range.indexCount);
            }
        }
    }
    if (request.colorStreams && !shadowPass) stream.setColorStream(nullptr);
}

// The decals the draw shows, each with the bind prepared for it on the game thread. A decal vertex names palette slots of the draw.
void recordDecals(const DrawRequest& request, SubStream& stream, MeshCursor* cursor) {
    const bool skinned = request.model->numBones > 1;
    if (const LightingState* light = request.decalLighting) stream.setLighting(light->ambientCube, light->lightCount, light->lights);
    setIdentityMap(stream, cursor);
    if (skinned && cursor->weights != kDecalBoneWeights) {
        cursor->weights = kDecalBoneWeights;
        stream.setNumBoneWeights(kDecalBoneWeights);
    }
    for (size_t i = 0; i < request.decals->shown.size(); ++i) {
        if (!request.decalBinds[i]) continue;
        const AppliedDecal& decal = *request.decals->shown[i].mesh;
        stream.bind(request.decalBinds[i]);
        stream.drawDynamic(decal.vertices.data(), static_cast<uint32_t>(decal.vertices.size()), decal.indices.data(), static_cast<uint32_t>(decal.indices.size()));
    }
}

// The model once more for every shadow of the frame, drawn with that shadow's material and projection.
void recordShadows(const DrawRequest& request, SubStream& stream, MeshCursor* cursor) {
    for (int s = 0; s < request.numShadows; ++s) {
        const bool flashlight = request.shadowIsFlashlight[s] != 0;
        if (!flashlight && !request.shadowBinds[s]) continue;
        setIdentityMap(stream, cursor);
        cursor->weights = -1;
        stream.setShadow(&request.shadowStates[s]);
        if (flashlight) {
            recordMeshes(request, stream, cursor, false);
            continue;
        }
        stream.bind(request.shadowBinds[s]);
        recordMeshes(request, stream, cursor, true);
    }
    if (request.numShadows) stream.setShadow(nullptr);
}

// Calls visit(mesh, texture, own) for every mesh the body and skin show, in draw order: the .mdl's texture index and its material.
template <class Visit>
void forEachShownMesh(const HardwareModel& model, const LodGeometry& geometry, const DrawArgs& args, Visit&& visit) {
    for (size_t part = 0; part < model.body.bodyParts.size(); ++part) {
        const ModelSpan* span = model.body.selectModel(part, args.body);
        if (!span) continue;
        for (uint32_t mesh = span->firstMesh; mesh < span->firstMesh + span->numMeshes; ++mesh) {
            if (geometry.meshes[mesh].numGroups == 0) continue;
            const int texture = model.body.textureOf(args.skin, geometry.groups[geometry.meshes[mesh].firstGroup].textureSlot);
            visit(mesh, texture, static_cast<size_t>(texture) < model.materials.size() ? model.materials[static_cast<size_t>(texture)] : nullptr);
        }
    }
}

// Whether the draw goes through the model's own materials: its model pass, or a flashlight, which draws them again.
bool drawsOwnMaterials(const DrawArgs& args) {
    if (args.passes & kPassModel) return true;
    return (args.passes & kPassShadows) && args.shadows &&
           std::any_of(args.shadows, args.shadows + args.numShadows, [](const ShadowCaster& shadow) { return !shadow.material && shadow.state.hasFlashlightState; });
}

}   // namespace

void recordDraw(const DrawRequest& request, SubStream& stream) {
    const HardwareModel& model = *request.model;

    const float modulation[4] = {request.context->color[0], request.context->color[1], request.context->color[2], request.context->alpha};
    stream.setColorModulation(modulation);
    const bool skinned = model.numBones > 1;
    if (!skinned) {
        if (request.numBones > 0) stream.setModelMatrix(request.poseToWorld[0]);
        stream.setNumBoneWeights(0);
    } else {
        stream.setBonePalette(request.poseToWorld, request.numBones);
    }

    MeshCursor cursor;
    if (request.passes & kPassModel) {
        // a rigid static prop's model pass, and nothing else of it, may be drawn grouped with other props'
        const bool groupable = request.groupable && !skinned;
        if (groupable) stream.setGroupable(true);
        recordMeshes(request, stream, &cursor, false);
        if (groupable) stream.setGroupable(false);
    }
    if ((request.passes & kPassDecals) && request.decals) recordDecals(request, stream, &cursor);
    if (request.passes & kPassShadows) recordShadows(request, stream, &cursor);
}

void RetireList::retire(std::unique_ptr<HardwareModel> model, uint64_t lastUseFrame) {
    retired_.push_back({std::move(model), lastUseFrame});
}

size_t RetireList::collect(uint64_t completedFrame) {
    const size_t before = retired_.size();
    std::erase_if(retired_, [completedFrame](const Entry& entry) { return entry.model->framePins == 0 && entry.lastUseFrame <= completedFrame; });
    return before - retired_.size();
}

// Stock's writes for one mesh (studiorender 0x45F0): the material drawn gets the modulation of the context. Behind a typed override the
// material it stands in front of gets full alpha, and a depth material's own colour is left alone.
void StudioDrawer::modulateMesh(const ContextBlock& block, const DrawArgs& args, int texture, void* own) {
    if (!args.modulates) return;
    const OverrideState::Choice choice = block.overrides.choose(texture, own);
    if (choice.type != OverrideType::Normal) {
        if (void* behind = block.overrides.behind(texture, own)) front_.modulate(behind, nullptr, 1.0f);
        if (choice.type != OverrideType::BuildShadows) return;
    }
    const bool wireframe = (block.config.flags & kConfigWireframe) && choice.material == own;
    if (choice.material && !wireframe) front_.modulate(choice.material, block.color, block.alpha);
}

// A shadow draws the model with its material as a normal override (0xDB40).
void StudioDrawer::modulateShadows(const ContextBlock& block, const DrawArgs& args) {
    if (!args.modulates || !(args.passes & kPassShadows) || !args.shadows) return;
    for (int s = 0; s < args.numShadows; ++s)
        if (args.shadows[s].material) front_.modulate(args.shadows[s].material, block.color, block.alpha);
}

void StudioDrawer::modulateUndrawn(const ContextBlock& block, const DrawArgs& args) {
    const HardwareModel* model = args.hardware ? hardwareModelOf(args.hardware) : nullptr;
    if (!model || args.hardware->numLods == 0) return;
    float metric = 0;
    const float sphere = args.lod == kLodComputed ? front_.pixelWidthOfSphere(args.origin, 0.5f) : 0.0f;
    const LodGeometry& geometry = model->lodGeometry[static_cast<size_t>(resolveDrawLod(*args.hardware, args.lod, sphere, &metric))];
    if (geometry.groups.empty()) return;
    if (drawsOwnMaterials(args)) forEachShownMesh(*model, geometry, args, [&](uint32_t, int texture, void* own) { modulateMesh(block, args, texture, own); });
    modulateShadows(block, args);
}

bool StudioDrawer::drawModel(StudioContext& context, const DrawArgs& args, DrawResults* results) {
    HardwareModel* model = args.hardware ? hardwareModelOf(args.hardware) : nullptr;
    if (!model || args.hardware->numLods == 0) return false;

    float metric = 0;
    const float sphere = args.lod == kLodComputed ? front_.pixelWidthOfSphere(args.origin, 0.5f) : 0.0f;
    const int lod = resolveDrawLod(*args.hardware, args.lod, sphere, &metric);
    if (results) {
        results->lodUsed = lod;
        results->lodMetric = metric;
    }
    const LodGeometry& geometry = model->lodGeometry[static_cast<size_t>(lod)];
    if (geometry.groups.empty()) return false;

    const ContextBlock* block = context.snapshot(front_);

    const bool modulated = block->color[0] != 1.0f || block->color[1] != 1.0f || block->color[2] != 1.0f || block->alpha != 1.0f;

    // The material of every mesh the body and skin show, in draw order; proxies run here, on the game thread. The pass
    // filters (opaque only, translucent only) skip a mesh by giving it no bind.
    // The lists live on the stack, not in the drawer: a proxy may be Lua that draws another model before this one is recorded.
    std::array<std::byte, 2048> listStorage;
    std::pmr::monotonic_buffer_resource lists(listStorage.data(), listStorage.size());
    std::pmr::vector<BindToken> binds(&lists);
    std::pmr::vector<uint32_t> meshIds(&lists);
    if (args.passes & (kPassModel | kPassShadows)) {
        const bool ownMaterials = drawsOwnMaterials(args);
        forEachShownMesh(*model, geometry, args, [&](uint32_t mesh, int texture, void* own) {
            // Before the bind, whose proxies may change the values; also for a mesh the pass filters out.
            if (ownMaterials) modulateMesh(*block, args, texture, own);
            void* chosen = block->overrides.pick(texture, own);
            const bool translucent = static_cast<size_t>(texture) < model->materials.size() && model->materialTranslucent[static_cast<size_t>(texture)];
            const bool filtered = ((args.flags & kDrawOpaqueOnly) && translucent) || ((args.flags & kDrawTranslucentOnly) && !translucent);
            // A shadow pass draws every mesh the model shows, whatever its own material.
            const bool wanted = (args.passes & kPassShadows) || !filtered;
            binds.push_back(chosen && wanted ? front_.prepareBind(chosen, args.proxyData, modulated) : BindToken{});
            meshIds.push_back(mesh);
        });
        if (!meshIds.empty()) modulateShadows(*block, args);
    }

    // Decals: the ones the list holds for this LOD now; each gets its bind here.
    std::shared_ptr<const DecalLodView> decalView;
    std::pmr::vector<BindToken> decalBinds(&lists);
    if ((args.passes & kPassDecals) && args.decals) {
        decalView = args.decals->view(lod);
        for (const ShownDecal& decal : decalView->shown) decalBinds.push_back(decal.material ? front_.prepareBind(decal.material, args.proxyData, modulated) : BindToken{});
    }
    std::pmr::vector<BindToken> shadowBinds(&lists);
    std::pmr::vector<ShadowState> shadowStates(&lists);
    std::pmr::vector<uint8_t> shadowIsFlashlight(&lists);
    if ((args.passes & kPassShadows) && args.shadows) {
        for (int s = 0; s < args.numShadows; ++s) {
            shadowBinds.push_back(args.shadows[s].material ? front_.prepareBind(args.shadows[s].material, args.shadows[s].proxyData, modulated) : BindToken{});
            shadowStates.push_back(args.shadows[s].state);
            shadowIsFlashlight.push_back(!args.shadows[s].material && args.shadows[s].state.hasFlashlightState ? 1 : 0);
        }
    }

    auto* request = new (front_.allocFrameData(sizeof(DrawRequest), 16)) DrawRequest();
    request->model = model;
    request->context = block;
    request->lod = lod;
    request->passes = args.passes;
    request->groupable = args.groupable;
    request->lighting = &block->lighting;
    request->decalLighting = args.decalLighting ? copyToArena(front_, &*args.decalLighting, 1) : nullptr;
    request->numBones = args.numBones;
    request->bones = copyToArena(front_, args.bones, static_cast<size_t>(args.numBones));
    request->poseToWorld = posedBones(front_, *model, request->bones, args.numBones, lod);
    request->numFlexWeights = args.flexWeights ? args.numFlexWeights : 0;
    request->flexWeights = args.flexWeights ? copyToArena(front_, args.flexWeights, static_cast<size_t>(args.numFlexWeights)) : nullptr;
    request->flexDelayedWeights = args.flexWeights && args.flexDelayedWeights ? copyToArena(front_, args.flexDelayedWeights, static_cast<size_t>(args.numFlexWeights)) : request->flexWeights;
    applyEyelids(args, request);
    request->numBinds = static_cast<int>(binds.size());
    request->binds = copyToArena(front_, binds.data(), binds.size());
    request->meshIds = copyToArena(front_, meshIds.data(), meshIds.size());
    request->decals = decalView.get();
    request->decalBinds = copyToArena(front_, decalBinds.data(), decalBinds.size());
    request->numShadows = static_cast<int>(shadowBinds.size());
    request->shadowBinds = copyToArena(front_, shadowBinds.data(), shadowBinds.size());
    request->shadowStates = copyToArena(front_, shadowStates.data(), shadowStates.size());
    request->shadowIsFlashlight = copyToArena(front_, shadowIsFlashlight.data(), shadowIsFlashlight.size());
    if (args.colorMeshes && (args.passes & kPassModel)) {
        // One per group of the LOD: the engine's array holds a colour mesh per group of every LOD, numbered as buildStockTree does.
        ColorStream* colorStreams = arenaArray<ColorStream>(front_, geometry.groups.size());
        for (size_t g = 0; g < geometry.groups.size(); ++g) {
            const ColorMeshInfo& source = args.colorMeshes[geometry.groups[g].colorMeshId];
            new (&colorStreams[g]) ColorStream{source.mesh, source.lightmap, source.lightmapData, source.vertexOffsetInBytes, source.vertexCount};
        }
        request->colorStreams = colorStreams;
    }
    prepareEyeGlints(args, request);
    request->slot = front_.reserveOrdered();

    ++model->framePins;
    model->lastUseFrame = front_.recordingFrame();
    pins_.push_back({model, front_.recordingFrame(), std::move(decalView)});
    ++draws_;

    if (mode_ == Mode::Inline) {
        SubStream* stream = front_.openSubStream(request->slot);
        recordDraw(*request, *stream);
        front_.closeSubStream(stream);
    } else {
        open_.push_back(request);
        if (open_.size() >= batchSize_) flush();
    }
    return true;
}

// Stock sets the eyelid flexes of every eyeball of a model before it draws the model's meshes (0x180013E40), from the weights of the other flexes.
void StudioDrawer::applyEyelids(const DrawArgs& args, DrawRequest* request) {
    if (!request->flexWeights || request->numBones == 0) return;
    const HardwareModel& model = *request->model;
    const std::span<float> weights(request->flexWeights, static_cast<size_t>(request->numFlexWeights));
    for (const EyeData& eye : model.eyes) {
        if (eye.record.nonFacs || model.body.selectedIndex(static_cast<size_t>(eye.bodyPart), args.body) != eye.model) continue;
        const BoneMatrix& bone = eyeBone(*request, eye.record);
        applyEyelidWeights(eye.record, bone, computeEyeFrame(eye.record, bone, request->context->view.eyeTarget, request->context->config), weights);
    }
}

// Stock makes the glint of an eye when it draws the eye (0x180024ED0, called from the mesh loop 0x1800101C0), on the game
// thread, and the draw that follows reads it at once. The draws are recorded later and on other threads, so the glint of every
// eye the draw shows is made here and the stream carries it to the place of the eye's draw.
void StudioDrawer::prepareEyeGlints(const DrawArgs& args, DrawRequest* request) {
    const HardwareModel& model = *request->model;
    if (!args.eyeGlint || model.eyes.empty() || request->numBones == 0 || (request->context->config.flags & kConfigWireframe)) return;
    const bool flashlight = std::any_of(request->shadowIsFlashlight, request->shadowIsFlashlight + request->numShadows, [](uint8_t is) { return is != 0; });
    if (!(request->passes & kPassModel) && !flashlight) return;

    const LodGeometry& geometry = model.lodGeometry[static_cast<size_t>(request->lod)];
    EyeGlintDraw* glints = nullptr;
    for (int b = 0; b < request->numBinds; ++b) {
        if (!request->binds[b]) continue;
        const MeshSpan& span = geometry.meshes[request->meshIds[b]];
        for (uint32_t g = span.firstGroup; g < span.firstGroup + span.numGroups; ++g) {
            const int eye = geometry.groups[g].eyeball;
            if (eye < 0) continue;
            if (!glints) {
                glints = arenaArray<EyeGlintDraw>(front_, model.eyes.size());
                std::uninitialized_fill_n(glints, model.eyes.size(), EyeGlintDraw{});
            }
            if (glints[eye].texture) continue;
            const MdlEyeball& eyeball = model.eyes[static_cast<size_t>(eye)].record;
            GlintJob job;
            job.eye = computeEyeFrame(eyeball, eyeBone(*request, eyeball), request->context->view.eyeTarget, request->context->config);
            job.eyeRadius = eyeball.radius;
            job.view = request->context->view;
            job.lightCount = request->lighting->lightCount;
            std::copy_n(request->lighting->lights, job.lightCount, job.lights);
            glints[eye] = args.eyeGlint->prepare(job, front_, args.glintOptions);
        }
    }
    request->eyeGlints = glints;
}

void StudioDrawer::setMode(Mode mode) {
    if (mode == mode_) return;
    flush();
    mode_ = mode;
}

void StudioDrawer::flush() {
    if (open_.empty()) return;
    std::vector<DrawRequest*> batch;
    batch.swap(open_);
    submit(std::move(batch));
}

void StudioDrawer::submit(std::vector<DrawRequest*> batch) {
    jobs_.submit([&front = front_, batch = std::move(batch)] {
        for (const DrawRequest* request : batch) {
            SubStream* stream = front.openSubStream(request->slot);
            recordDraw(*request, *stream);
            front.closeSubStream(stream);
        }
    });
}

void StudioDrawer::releaseFinishedFrames(RetireList* retired) {
    const uint64_t completed = front_.completedFrame();
    std::erase_if(pins_, [completed](const Pinned& pin) {
        if (pin.frame > completed) return false;
        --pin.model->framePins;
        return true;
    });
    if (retired) retired->collect(completed);
}

void StudioDrawer::unload(StudioHardwareData* hardware, RetireList* retired) {
    HardwareModel* model = hardwareModelOf(hardware);
    if (!model) return;
    *hardware = StudioHardwareData{};
    retired->retire(std::unique_ptr<HardwareModel>(model), model->lastUseFrame);
}

}   // namespace sr
