#include "draw_request.h"

#include "bone_pose.h"
#include "eyes.h"
#include "vec_math.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <memory_resource>
#include <new>
#include <span>
#include <utility>
#include <xmmintrin.h>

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

// Arithmetic under another thread's rounding and denormal modes. The engine has the game thread flush denormals; a worker does not.
class FloatStateScope {
public:
    explicit FloatStateScope(uint32_t state) : saved_(_mm_getcsr()) { _mm_setcsr(state); }
    ~FloatStateScope() { _mm_setcsr(saved_); }
    FloatStateScope(const FloatStateScope&) = delete;
    FloatStateScope& operator=(const FloatStateScope&) = delete;

private:
    const uint32_t saved_;
};

// The matrices the draw's vertices are moved by. Stock DrawModel converts the bones the LOD's vertices use and leaves the others as an
// earlier draw set them; here those keep the engine's matrix.
void poseBones(DrawRequest* request) {
    request->poseToWorld = request->bones;
    if (!request->poseRoom) return;
    const std::vector<BonePose>& poses = request->model->bonePoses;
    const size_t numBones = static_cast<size_t>(request->numBones);
    std::memcpy(request->poseRoom, request->bones, sizeof(BoneMatrix) * numBones);
    computePoseToWorld({poses.data(), (std::min)(poses.size(), numBones)}, kBoneUsedByVertexLod0 << request->lod, request->bones, request->poseRoom);
    request->poseToWorld = request->poseRoom;
}

// Which bone map the sub-stream currently holds: none set yet means every bone in the slot of its number.
constexpr uint32_t kIdentityMap = 0xFFFFFFFFu;
constexpr BoneMatrix kIdentityBone = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};

// What the sub-stream's bone state is, so a range sets the map and weight count only when they change.
struct MeshCursor {
    uint32_t map = kIdentityMap;
    int weights = -1;

    // Whether vertices of `palette` are skinned right with the map there is; slot 0 may hold another bone.
    bool skins(const HardwareModel& model, uint32_t palette) const {
        return map != kIdentityMap && model.palettes[map].skinning == model.palettes[palette].skinning;
    }
};

// Whether `next` goes on where `range` ends with another bone in slot 0 only (DrawRange).
bool joins(const HwRange& range, const HwRange& next) {
    return next.baseVertex == range.baseVertex && next.firstIndex == range.firstIndex + range.indexCount && next.weightClass == range.weightClass;
}

FlexWeights flexWeightsOf(const DrawRequest& request) {
    const float* delayed = request.flexDelayedWeights ? request.flexDelayedWeights : request.flexWeights;
    return {{request.flexWeights, static_cast<size_t>(request.numFlexWeights)}, {delayed, static_cast<size_t>(request.numFlexWeights)}};
}

void recordGroupMorph(const DrawRequest& request, const LodGeometry& geometry, const HwGroup& group, uint32_t groupIndex, GeometryHandle handle, SubStream& stream) {
    const FlexWeights weights = flexWeightsOf(request);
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

// Whether the eye is drawn with the body and its eyelids are set by flexes.
bool setsEyelids(const HardwareModel& model, const EyeData& eye, int body) {
    return !eye.record.nonFacs && model.body.selectedIndex(static_cast<size_t>(eye.bodyPart), body) == eye.model;
}

// Stock sets the eyelid flexes of every eyeball of a model before it draws the model's meshes (0x180013E40), from the weights of the other flexes.
void applyEyelids(DrawRequest* request) {
    if (!request->eyelidRoom) return;
    const std::span<float> weights(std::exchange(request->eyelidRoom, nullptr), static_cast<size_t>(request->numFlexWeights));
    std::memcpy(weights.data(), request->flexWeights, weights.size_bytes());
    request->flexWeights = weights.data();
    const HardwareModel& model = *request->model;
    for (const EyeData& eye : model.eyes) {
        if (!setsEyelids(model, eye, request->body)) continue;
        const BoneMatrix& bone = eyeBone(*request, eye.record);
        applyEyelidWeights(eye.record, bone, computeEyeFrame(eye.record, bone, request->context->view.eyeTarget, request->context->config), weights);
    }
}

// The eye's iris projection and glint, before the group that draws the eye (docs 3.5).
void recordEyeParams(const DrawRequest& request, const HwGroup& group, SubStream& stream) {
    if (group.eyeball < 0 || request.numBones == 0) return;
    const MdlEyeball& eyeball = request.model->eyes[static_cast<size_t>(group.eyeball)].record;
    stream.setEyeParams(computeEyeParams(eyeball, eyeBone(request, eyeball), request.context->view.eyeTarget, request.context->config));
    if (request.eyeGlints && request.eyeGlints[group.eyeball].texture) stream.setGlint(request.eyeGlints[group.eyeball]);
}

// The flex weights of every group that will be drawn, before the first: the morphs of several groups are accumulated in one pass.
void recordMorphs(const DrawRequest& request, const LodGeometry& geometry, SubStream& stream) {
    if (!request.flexWeights) return;
    for (int b = 0; b < request.numBinds; ++b) {
        if (!request.binds[b]) continue;
        const MeshSpan& span = geometry.meshes[request.meshIds[b]];
        for (uint32_t g = span.firstGroup; g < span.firstGroup + span.numGroups; ++g) {
            const HwGroup& group = geometry.groups[g];
            if ((group.flags & kGroupFlexed) && group.numFlexDeltas) recordGroupMorph(request, geometry, group, g, geometry.geometries[group.geometry], stream);
        }
    }
}

// Meshes in draw order, each with its bind.
void recordMeshes(const DrawRequest& request, SubStream& stream, MeshCursor* cursor) {
    const HardwareModel& model = *request.model;
    const LodGeometry& geometry = model.lodGeometry[static_cast<size_t>(request.lod)];
    const bool skinned = model.numBones > 1;
    recordMorphs(request, geometry, stream);
    for (int b = 0; b < request.numBinds; ++b) {
        const BindToken bind = request.binds[b];
        if (!bind) continue;
        stream.bind(bind);
        const MeshSpan& span = geometry.meshes[request.meshIds[b]];
        for (uint32_t g = span.firstGroup; g < span.firstGroup + span.numGroups; ++g) {
            const HwGroup& group = geometry.groups[g];
            const GeometryHandle handle = geometry.geometries[group.geometry];
            if (request.colorStreams) {
                const ColorStream& colors = request.colorStreams[g];
                stream.setColorStream(colors.mesh ? &colors : nullptr);
            }
            recordEyeParams(request, group, stream);
            for (uint32_t r = 0; r < group.numRanges; ++r) {
                HwRange range = geometry.ranges[group.firstRange + r];
                if (!bind.readsModelMatrix)
                    for (; r + 1 < group.numRanges && joins(range, geometry.ranges[group.firstRange + r + 1]); ++r)
                        range.indexCount += geometry.ranges[group.firstRange + r + 1].indexCount;
                if (skinned) {
                    if (range.weightClass != cursor->weights) {
                        cursor->weights = range.weightClass;
                        stream.setNumBoneWeights(cursor->weights);
                    }
                    if (range.palette == kNoPalette) {
                        setIdentityMap(stream, cursor);
                    } else if (range.palette != cursor->map && (bind.readsModelMatrix || !cursor->skins(model, range.palette))) {
                        cursor->map = range.palette;
                        const std::vector<uint16_t>& bones = model.palettes[range.palette].bones;
                        stream.setBoneMap(bones.data(), static_cast<int>(bones.size()));
                    }
                }
                stream.drawGeometry(handle, range.baseVertex, range.firstIndex, range.indexCount);
            }
        }
    }
    if (request.colorStreams) stream.setColorStream(nullptr);
}

// Moves the vertices of a decal as the flexes of the draw do.
void flexDecal(const DrawRequest& request, const AppliedDecal& decal, DynamicVertex* out) {
    if (!request.flexWeights || decal.flexDeltas.empty()) return;
    thread_local std::vector<MorphDelta> moved;
    moved.assign(decal.vertices.size(), MorphDelta{});
    if (accumulateFlexes(decal.flexDeltas, request.model->flexRecords, flexWeightsOf(request), moved) == 0) return;
    const auto add = [](float (&to)[3], const Vec3& delta) {
        to[0] += delta.x;
        to[1] += delta.y;
        to[2] += delta.z;
    };
    for (size_t i = 0; i < moved.size(); ++i) {
        add(out[i].position, moved[i].position);
        add(out[i].normal, moved[i].normal);
    }
}

// The vertices of all shown decals where the flexes and, for a model with bones, the bones have them: then in the world. One decal after
// the other.
void placeDecalVertices(const DrawRequest& request) {
    DynamicVertex* placed = request.placedDecals;
    for (const ShownDecal& decal : request.decals->shown) {
        DynamicVertex* const first = placed;
        placed = std::copy(decal.mesh->vertices.begin(), decal.mesh->vertices.end(), placed);
        flexDecal(request, *decal.mesh, first);
    }
    if (request.model->numBones <= 1) return;
    constexpr float kOffTheSkin = 0.1f;   // along the normal (stock 0x90B6C, at 0x8DDE and 0x9931); a model with one bone has it on the skin
    for (DynamicVertex& vertex : std::span(request.placedDecals, placed)) {
        float position[3] = {}, normal[3] = {};
        for (int k = 0; k < vertex.numBones; ++k) {
            if (vertex.bone[k] >= request.numBones) continue;
            const auto& bone = request.poseToWorld[vertex.bone[k]].m;
            for (int row = 0; row < 3; ++row) {
                const float turned = bone[row][0] * vertex.normal[0] + bone[row][1] * vertex.normal[1] + bone[row][2] * vertex.normal[2];
                const float moved = bone[row][0] * vertex.position[0] + bone[row][1] * vertex.position[1] + bone[row][2] * vertex.position[2] + bone[row][3];
                position[row] += vertex.weight[k] * moved;
                normal[row] += vertex.weight[k] * turned;
            }
        }
        if (vertex.numBones > 1) normalizeLikeStock(normal);   // 0xB4A0
        for (int row = 0; row < 3; ++row) vertex.position[row] = position[row] + kOffTheSkin * normal[row];
        std::memcpy(vertex.normal, normal, sizeof normal);
        vertex.numBones = 0;
    }
}

// The decals the draw shows, each with the bind prepared for it on the game thread. Those of a model with bones are placed first, as
// in stock without hardware morphs (0x8435): a decal's vertices name bones of the model, which can have more than the shaders' 53.
// They are drawn with the colour their material has, not the draw's: stock modulates only the model's meshes (0x45F0, not 0x82E0).
void recordDecals(const DrawRequest& request, SubStream& stream, MeshCursor* cursor) {
    constexpr float kOwnColour[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    stream.setColorModulation(kOwnColour);
    const bool skinned = request.model->numBones > 1;
    if (const LightingState* light = request.decalLighting) stream.setLighting(light->ambientCube, light->lightCount, light->lights);
    const DynamicVertex* placed = request.placedDecals;
    if (skinned) {
        stream.setBonePalette(&kIdentityBone, 1);
        stream.setNumBoneWeights(0);
    }
    for (size_t i = 0; i < request.decals->shown.size(); ++i) {
        const AppliedDecal& decal = *request.decals->shown[i].mesh;
        const DynamicVertex* vertices = placed ? placed : decal.vertices.data();
        if (placed) placed += decal.vertices.size();
        if (!request.decalBinds[i]) continue;
        stream.bind(request.decalBinds[i]);
        stream.drawDynamic(vertices, static_cast<uint32_t>(decal.vertices.size()), decal.indices.data(), static_cast<uint32_t>(decal.indices.size()));
    }
    if (skinned) {
        stream.setBonePalette(request.poseToWorld, request.numBones);   // for the flashlights
        *cursor = {};
    }
}

void setDrawColour(const DrawRequest& request, SubStream& stream) {
    const float modulation[4] = {request.context->color[0], request.context->color[1], request.context->color[2], request.context->alpha};
    stream.setColorModulation(modulation);
}

// The model once more for every flashlight, drawn with its projection (stock 0xDB40).
void recordShadows(const DrawRequest& request, SubStream& stream, MeshCursor* cursor) {
    if (request.numFlashlights) setDrawColour(request, stream);
    for (int s = 0; s < request.numFlashlights; ++s) {
        setIdentityMap(stream, cursor);
        cursor->weights = -1;
        stream.setShadow(&request.flashlights[s]);
        recordMeshes(request, stream, cursor);
    }
    if (request.numFlashlights) stream.setShadow(nullptr);
}

// The decals once more for every flashlight, after the model has had them all (stock 0xDA50).
void recordLitDecals(const DrawRequest& request, SubStream& stream, MeshCursor* cursor) {
    for (int s = 0; s < request.numFlashlights; ++s) {
        stream.setShadow(&request.flashlights[s]);
        recordDecals(request, stream, cursor);
    }
    if (request.numFlashlights) stream.setShadow(nullptr);
}

// The meshes one body and skin show, in draw order, behind their head.
void addShownMeshes(const HardwareModel& model, int lod, ShownMesh::Selection of, std::vector<ShownMesh>* lists) {
    const LodGeometry& geometry = model.lodGeometry[static_cast<size_t>(lod)];
    const size_t head = lists->size();
    lists->push_back({{.of = of}, {.count = 0}, {.lod = static_cast<int16_t>(lod)}});
    for (size_t part = 0; part < model.body.bodyParts.size(); ++part) {
        const ModelSpan* span = model.body.selectModel(part, of.body);
        if (!span) continue;
        for (uint32_t mesh = span->firstMesh; mesh < span->firstMesh + span->numMeshes; ++mesh) {
            if (geometry.meshes[mesh].numGroups == 0) continue;
            const HwGroup& group = geometry.groups[geometry.meshes[mesh].firstGroup];
            const int texture = model.body.textureOf(of.skin, group.textureSlot);
            void* const own = static_cast<size_t>(texture) < model.materials.size() ? model.materials[static_cast<size_t>(texture)] : nullptr;
            lists->push_back({{.material = own}, {.mesh = mesh}, {.texture = static_cast<int16_t>(texture)}, static_cast<int16_t>(group.eyeball)});
        }
    }
    (*lists)[head].count = static_cast<uint32_t>(lists->size() - head - 1);
}

// One of the lists. Its entries are asked for one by one, as the lists may have moved after a proxy ran.
struct ShownMeshes {
    const std::vector<ShownMesh>* lists;
    size_t first;
    uint32_t count;
    const ShownMesh& operator[](uint32_t i) const { return (*lists)[first + i]; }
};

// `spare` takes the list of a model drawn with more bodies and skins than are kept.
ShownMeshes shownMeshes(HardwareModel& model, int lod, int body, int skin, std::vector<ShownMesh>* spare) {
    constexpr size_t kMaxKept = 1024;   // entries, 16 KB
    const ShownMesh::Selection of{model.bodyValues ? body % model.bodyValues : body, skin};
    std::vector<ShownMesh>* lists = &model.shown;
    size_t head = 0;
    while (head < lists->size() && !((*lists)[head].of == of && (*lists)[head].lod == lod)) head += (*lists)[head].count + 1;
    if (head == lists->size()) {
        if (head >= kMaxKept) {
            lists = spare;
            head = 0;
        }
        addShownMeshes(model, lod, of, lists);
    }
    return {lists, head + 1, (*lists)[head].count};
}

}   // namespace

void recordDraw(DrawRequest& request, SubStream& stream) {
    const HardwareModel& model = *request.model;
    {
        const FloatStateScope asGameThread(request.floatState);
        poseBones(&request);
        applyEyelids(&request);
    }

    setDrawColour(request, stream);
    const bool skinned = model.numBones > 1;
    if (!skinned) {
        if (request.numBones > 0) stream.setModelMatrix(request.poseToWorld[0]);
        stream.setNumBoneWeights(0);
    } else {
        stream.setBonePalette(request.poseToWorld, request.numBones);
    }

    if ((request.passes & (kPassDecals | kPassLitDecals)) && request.placedDecals) placeDecalVertices(request);

    MeshCursor cursor;
    if (request.passes & kPassModel) {
        // a rigid static prop's model pass, and nothing else of it, may be drawn grouped with other props'
        const bool groupable = request.groupable && !skinned;
        if (groupable) stream.setGroupable(true);
        recordMeshes(request, stream, &cursor);
        if (groupable) stream.setGroupable(false);
    }
    if ((request.passes & kPassDecals) && request.decals) recordDecals(request, stream, &cursor);
    if (request.passes & kPassShadows) recordShadows(request, stream, &cursor);
    if ((request.passes & kPassLitDecals) && request.decals) recordLitDecals(request, stream, &cursor);
}

void RetireList::retire(std::unique_ptr<HardwareModel> model, uint64_t lastUseFrame) {
    retired_.push_back({std::move(model), lastUseFrame});
}

size_t RetireList::collect(uint64_t completedFrame) {
    const size_t before = retired_.size();
    std::erase_if(retired_, [completedFrame](const Entry& entry) { return entry.lastUseFrame <= completedFrame; });
    return before - retired_.size();
}

// One way through the meshes: with which overrides and skin, for whom the proxies run, and the draw that takes the binds (null: nothing is drawn).
struct StudioDrawer::MeshPass {
    const OverrideState& overrides;
    void* proxyData;
    const ShownMeshes& meshes;
    const LightingState* lighting;                             // for the glint of an eye
    DrawRequest* into;
    void* lightmap = nullptr;                                  // of the draw's colour meshes: the first one's (stock 0x4C6B)
    std::pmr::vector<EyeGlintDraw>* glints = nullptr;          // of the eyes gone through, by eyeball
    bool again = false;                                        // for a flashlight: the stream carries the first time's binds out once more
    void** bound = nullptr;                                    // takes the material of the last mesh gone through, if there is one
};

static bool isFlashlight(const ShadowCaster& shadow) { return !shadow.material && shadow.state.hasFlashlightState; }

struct StudioDrawer::Entered {
    void* material = nullptr;   // to bind; null when the mesh is left out
    bool proxies = false;       // the material runs proxies, once more with the bind
    bool ran = false;           // going through the mesh again would write again: a proxy was called, or a shadow took its mesh's material
    RenderFront::Ready ready = RenderFront::Ready::Proxies;   // what the front said; Proxies too when it was not asked: $lightmap is still to be seen to
    bool plain = false;         // drawn in whichever pass comes first, however translucent
};

// What stock does with one mesh before its bind (studiorender 0x45F0): the material drawn gets the modulation of the context, then its
// proxies run. Behind a typed override the material it stands in front of gets full alpha; a shadow build binds it as well. A depth
// pass draws with the depth material that suits it, whatever material came with the override, and leaves that one's colour alone. The
// last thing before the bind is the lightmap.
StudioDrawer::Entered StudioDrawer::enterMesh(const ContextBlock& block, const DrawArgs& args, const MeshPass& pass, int texture, void* own) {
    const OverrideState::Choice choice = pass.overrides.choose(texture, own);
    if (!args.runsProxies && choice.type == OverrideType::Normal) return {choice.material};   // what the first instance left in the material holds
    const Entered entered = readyMaterial(block, args, pass, choice, texture, own);
    if (entered.material && entered.ready == RenderFront::Ready::Proxies) front_.setLightmap(entered.material, pass.lightmap);
    return entered;
}

StudioDrawer::Entered StudioDrawer::readyMaterial(const ContextBlock& block, const DrawArgs& args, const MeshPass& pass, const OverrideState::Choice& choice, int texture, void* own) {
    Entered entered;
    entered.material = choice.material;
    if (!args.modulates || ((block.config.flags & kConfigWireframe) && choice.type == OverrideType::Normal && choice.material == own)) {
        entered.plain = true;
        return entered;
    }
    if (choice.type != OverrideType::Normal) {
        void* behind = pass.overrides.behind(texture, own);
        if (behind && front_.modulate(behind, nullptr, 1.0f) && choice.type == OverrideType::BuildShadows && args.runsProxies) {
            front_.runProxies(behind, pass.proxyData);
            entered.ran = true;
        }
        if (choice.type == OverrideType::BuildShadows) {
            front_.setShadowedMaterial(choice.material, behind);
            entered.ran = true;   // the next mesh leaves another in the same material
        }
        if (choice.type != OverrideType::BuildShadows) {
            entered.material = behind ? front_.depthMaterial(behind, static_cast<int>(choice.type)) : nullptr;
            entered.ran = true;   // the next mesh may copy its values into the same one
            return entered;
        }
    }
    if (!choice.material) return entered;
    entered.ready = front_.ready(choice.material, block.color, block.alpha, pass.lightmap);
    if (entered.ready == RenderFront::Ready::Proxies && args.runsProxies) {
        entered.proxies = entered.ran = true;
        front_.runProxies(choice.material, pass.proxyData);
    }
    return entered;
}

void* StudioDrawer::enterRenderMesh(const ContextBlock& block, const OverrideState& overrides, const DrawArgs& args, void* material) {
    const MeshPass pass{overrides, args.proxyData, {}, args.lighting, nullptr};
    return enterMesh(block, args, pass, 0, material).material;
}

// Stock leaves the glint and the projections of an eye in its material's variables, not in wireframe and not without eyes (0xFFC0). A
// glint is made only for a material with $glint. After one that is drawn into the render target stock binds the eye's material again for
// the same entity (0x261C0), so its proxies run once more, before the variables are written.
void StudioDrawer::enterEye(const ContextBlock& block, const HardwareModel& model, const DrawArgs& args, const MeshPass& pass, int eye, const Entered& entered) {
    if (args.numBones == 0 || !args.bones || (block.config.flags & kConfigWireframe) || !(block.config.flags & kConfigEyes)) return;
    const MdlEyeball& eyeball = model.eyes[static_cast<size_t>(eye)].record;
    const BoneMatrix& bone = args.bones[eyeball.bone >= 0 && eyeball.bone < args.numBones ? eyeball.bone : 0];
    const EyeFrame frame = computeEyeFrame(eyeball, bone, block.view.eyeTarget, block.config);
    if (args.eyeGlint && front_.takesGlint(entered.material)) {
        const EyeGlintDraw glint = glintOf(block, model, args, pass, eye, frame);
        const bool bindRunsThem = (pass.into || pass.again) && front_.bindRunsProxies();
        if (glint.vertices && entered.proxies && !bindRunsThem) front_.runProxies(entered.material, pass.proxyData);
        if (glint.texture) front_.writeEyeGlint(entered.material, glint.texture);
    }
    front_.writeEyeVars(entered.material, computeEyeVars(eyeball, bone, frame, block.view));
}

// Stock makes the glint of an eye when it draws the eye (0x24ED0) and the draw reads it at once. The draws are recorded later and on other
// threads: the glint is made here, once per eyeball of the draw, and the stream carries it to the place of the eye's draw.
EyeGlintDraw StudioDrawer::glintOf(const ContextBlock& block, const HardwareModel& model, const DrawArgs& args, const MeshPass& pass, int eye, const EyeFrame& frame) {
    const size_t index = static_cast<size_t>(eye);
    if (pass.glints && index < pass.glints->size() && (*pass.glints)[index].texture) return (*pass.glints)[index];
    GlintJob job;
    job.eye = frame;
    job.eyeRadius = model.eyes[index].record.radius;
    job.view = block.view;
    job.lightCount = pass.lighting->lightCount;
    std::copy_n(pass.lighting->lights, job.lightCount, job.lights);
    const EyeGlintDraw glint = args.eyeGlint->prepare(job, front_, args.glintOptions);
    if (pass.glints) {
        pass.glints->resize(model.eyes.size());
        (*pass.glints)[index] = glint;
    }
    return glint;
}

// Stock goes through all meshes for the opaque ones, and once more through all of them when it met a translucent one (0x13FD0): every
// proxy of the model then runs again. Whether a mesh is translucent is asked after its proxies, which may change it. Where nothing ran the
// second round would change nothing, and the translucent meshes are only drawn after the others. Returns Entered::ran of all meshes.
bool StudioDrawer::walkMeshes(const ContextBlock& block, const HardwareModel& model, const DrawArgs& args, const MeshPass& pass) {
    const int only = args.flags & (kDrawOpaqueOnly | kDrawTranslucentOnly);
    const bool tinted = block.color[0] != 1.0f || block.color[1] != 1.0f || block.color[2] != 1.0f || block.alpha != 1.0f;
    bool ran = false, met = false;
    void* last = nullptr;
    std::array<std::byte, 512> storage;
    std::pmr::monotonic_buffer_resource memory(storage.data(), storage.size());
    std::pmr::vector<std::pair<ShownMesh, void*>> translucent(&memory);
    const auto enterEyeOf = [&](const ShownMesh& shown, const Entered& entered) {
        if (shown.eye >= 0) enterEye(block, model, args, pass, shown.eye, entered);
    };
    const auto add = [&](uint32_t mesh, void* material) {
        BindToken bind = front_.prepareBind(material, pass.proxyData, tinted);
        if (model.numBones > 1 && bind) bind.readsModelMatrix = front_.readsModelMatrix(material);
        pass.into->binds[pass.into->numBinds] = bind;
        pass.into->meshIds[pass.into->numBinds++] = mesh;
    };
    if (pass.meshes.count > 1)
        for (uint32_t i = 0; i < pass.meshes.count; ++i) front_.expectDraw(pass.meshes[i].material);
    const auto round = [&](bool second) {
        for (uint32_t i = 0; i < pass.meshes.count; ++i) {
            const ShownMesh shown = pass.meshes[i];
            const Entered entered = enterMesh(block, args, pass, shown.texture, shown.material);
            ran |= entered.ran;
            if (!entered.material) continue;
            last = entered.material;   // stock binds it before it asks which pass it belongs to
            const bool bindRuns = front_.bindRunsProxies();
            if (entered.proxies && !bindRuns) front_.runProxies(entered.material, pass.proxyData);
            const bool blended = entered.plain                                      ? second
                                 : entered.ready == RenderFront::Ready::Proxies ? front_.isTranslucent(entered.material)
                                                                                : entered.ready == RenderFront::Ready::Translucent;
            met |= blended;
            if (blended == second) {
                enterEyeOf(shown, entered);
                if (pass.into) {
                    add(shown.mesh, entered.material);
                    continue;
                }
                if (pass.again && bindRuns) continue;
            }
            if (entered.proxies && bindRuns) front_.runProxies(entered.material, pass.proxyData);
            if (!second && blended && pass.into && only == 0) translucent.emplace_back(shown, entered.material);
        }
    };
    const auto finish = [&] {
        if (last && pass.bound) *pass.bound = last;
        return ran;
    };
    if (only == kDrawTranslucentOnly) {
        round(true);
        return finish();
    }
    round(false);
    if (!met || only != 0) return finish();
    if (ran) round(true);
    else for (const auto& [shown, material] : translucent) {
        enterEyeOf(shown, {material});
        add(shown.mesh, material);
    }
    return finish();
}

// One bind per material of the list, without an entity (stock 0x84F0).
void StudioDrawer::runDecalProxies(const DecalLodView& decals) {
    const auto& shown = decals.shown;
    for (auto decal = shown.begin(); decal != shown.end(); ++decal) {
        if (!decal->material || !front_.hasProxies(decal->material)) continue;
        if (decal == shown.begin() || std::prev(decal)->material != decal->material) front_.runProxies(decal->material, nullptr);
    }
}

// What a draw binds, in the order it is drawn. It belongs to the draw, not to the drawer: a proxy may be Lua that draws another model
// before this one is recorded.
struct StudioDrawer::Prepared {
    explicit Prepared(std::pmr::memory_resource* memory) : decalBinds(memory), glints(memory) {}
    DrawRequest* request = nullptr;          // with the binds of the model's own pass
    std::pmr::vector<BindToken> decalBinds;
    std::pmr::vector<EyeGlintDraw> glints;   // one per eyeball of the model, or none
    std::shared_ptr<const DecalLodView> decals;
};

// The materials of a draw in the order stock goes through them (0x5BF30, 0x5C820): the model, its decals, the model again for every
// flashlight, the decals again for every flashlight. A shadow with a material draws nothing: stock goes through the meshes for it without
// their flags, and leaves each out for that (0x122B3). Modulation and proxies happen here, on the
// game thread, whether the draw is seen or not; `out` takes the binds, and is null for a draw that is left out.
void* StudioDrawer::prepare(const ContextBlock& block, HardwareModel& model, int lod, const DrawArgs& args, const LightingState* lighting, Prepared* out) {
    std::vector<ShownMesh> spare;
    const ShownMeshes meshes = shownMeshes(model, lod, args.body, args.skin, &spare);
    if (out) {
        // One piece for the request and its binds: two for a mesh whose proxy makes it translucent after the opaque ones were drawn.
        const size_t mostBinds = size_t{2} * meshes.count;
        static_assert(alignof(DrawRequest) <= 16 && sizeof(DrawRequest) % alignof(BindToken) == 0);
        auto* room = static_cast<std::byte*>(front_.allocFrameData(sizeof(DrawRequest) + mostBinds * (sizeof(BindToken) + sizeof(uint32_t)), 16));
        out->request = new (room) DrawRequest();
        out->request->binds = reinterpret_cast<BindToken*>(room + sizeof(DrawRequest));
        out->request->meshIds = reinterpret_cast<uint32_t*>(out->request->binds + mostBinds);
    }
    // Counted first: a proxy that draws a model may change the front's list of shadows.
    const std::span<const ShadowCaster> shadows(args.shadows, args.shadows ? static_cast<size_t>(args.numShadows) : 0);
    const auto flashlights = std::count_if(shadows.begin(), shadows.end(), isFlashlight);
    MeshPass own{block.overrides, args.proxyData, meshes, lighting, out ? out->request : nullptr,
                 args.colorMeshes ? args.colorMeshes->lightmap : nullptr, out ? &out->glints : nullptr};
    void *boundMesh = nullptr, *bound = nullptr;
    own.bound = &boundMesh;
    bool gone = false, ran = false;   // through the model's own materials
    const auto goThrough = [&] {
        if (!gone || ran) ran = walkMeshes(block, model, args, own);   // else it would change nothing
        own.into = nullptr;           // the flashlights draw with the binds of the first time
        own.again = out != nullptr;
        gone = true;
        if (boundMesh) bound = boundMesh;
    };
    if (args.passes & kPassModel) goThrough();

    std::shared_ptr<const DecalLodView> decals;
    const bool wantsDecals = (args.passes & (kPassDecals | kPassLitDecals)) && args.decals;
    if (wantsDecals) decals = args.decals->view(lod);
    const auto goThroughDecals = [&] {
        if (args.runsProxies && !(out && front_.bindRunsProxies())) runDecalProxies(*decals);
        for (const ShownDecal& decal : decals->shown)
            if (decal.material) bound = decal.material;
    };
    if (decals) {
        if (args.passes & kPassDecals) goThroughDecals();
        if (out) {
            out->decalBinds.reserve(decals->shown.size());
            for (const ShownDecal& decal : decals->shown) out->decalBinds.push_back(decal.material ? front_.prepareBind(decal.material, nullptr, false) : BindToken{});
        }
    }
    if (args.passes & kPassShadows)
        for (auto i = flashlights; i > 0; --i) goThrough();
    if (decals && (args.passes & kPassLitDecals))
        for (auto i = flashlights; i > 0; --i) goThroughDecals();
    if (out) out->decals = std::move(decals);
    return bound;
}

void StudioDrawer::passUndrawn(const ContextBlock& block, const DrawArgs& args, DrawResults* results) {
    HardwareModel* model = args.hardware ? hardwareModelOf(args.hardware) : nullptr;
    if (!model || args.hardware->numLods == 0) return;
    float metric = 0;
    const float sphere = args.lod == kLodComputed ? front_.pixelWidthOfSphere(args.origin, 0.5f) : 0.0f;
    const int lod = resolveDrawLod(*args.hardware, args.lod, sphere, &metric);
    if (results) {
        results->lodUsed = lod;
        results->lodMetric = metric;
    }
    if (model->lodsWithGroups & 1u << lod)
        if (void* bound = prepare(block, *model, lod, args, args.lighting, nullptr); bound && args.leavesBound) front_.leaveBound(bound);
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
    if (!(model->lodsWithGroups & 1u << lod)) return false;

    struct Draw {
        explicit Draw(RenderFront& of) : front(of) { front.beginDraw(); }
        ~Draw() { front.endDraw(); }
        RenderFront& front;
    } draw(front_);
    const ContextBlock* block = context.snapshot(front_);

    std::array<std::byte, 2048> listStorage;
    std::pmr::monotonic_buffer_resource lists(listStorage.data(), listStorage.size());
    std::pmr::vector<ShadowState> flashlights(&lists);
    if ((args.passes & (kPassShadows | kPassLitDecals)) && args.shadows)
        for (int s = 0; s < args.numShadows; ++s)
            if (isFlashlight(args.shadows[s])) flashlights.push_back(args.shadows[s].state);
    // A proxy may be Lua that sets other lights before the glint of an eye is made.
    std::optional<LightingState> glintLight;
    if (args.eyeGlint && model->hasEyes) glintLight = *args.lighting;
    Prepared prepared(&lists);
    void* const bound = prepare(*block, *model, lod, args, glintLight ? &*glintLight : nullptr, &prepared);

    DrawRequest* const request = prepared.request;
    request->model = model;
    request->context = block;
    request->lod = lod;
    request->body = args.body;
    request->floatState = _mm_getcsr();
    request->passes = args.passes;
    request->groupable = args.groupable;
    request->decalLighting = args.decalLighting ? copyToArena(front_, &*args.decalLighting, 1) : nullptr;
    // Asked here, as a proxy may have had the buffer closed.
    const uint64_t dataSerial = front_.frameDataSerial();
    const auto inPlace = [&](uint64_t lentAt) { return lentAt != 0 && lentAt == dataSerial; };
    if (args.rigid) {
        request->numBones = std::max(model->numBones, 1);
        BoneMatrix* bones = arenaArray<BoneMatrix>(front_, static_cast<size_t>(request->numBones));
        std::fill_n(bones, request->numBones, args.bones[0]);
        request->bones = bones;
    } else {
        const size_t numBones = static_cast<size_t>(args.numBones);
        request->numBones = args.numBones;
        request->bones = inPlace(args.bonesLentAt) ? args.bones : copyToArena(front_, args.bones, numBones);
        if (!model->bonePoses.empty()) request->poseRoom = arenaArray<BoneMatrix>(front_, numBones);
    }
    if (args.flexWeights) {
        const size_t numWeights = static_cast<size_t>(args.numFlexWeights);
        const auto weights = [&](const float* callers) { return !callers || inPlace(args.flexesLentAt) ? callers : copyToArena(front_, callers, numWeights); };
        request->numFlexWeights = args.numFlexWeights;
        request->flexWeights = weights(args.flexWeights);
        request->flexDelayedWeights = weights(args.flexDelayedWeights);
        const auto isSet = [&](const EyeData& eye) { return setsEyelids(*model, eye, args.body); };
        if (request->numBones != 0 && model->hasEyes && std::any_of(model->eyes.begin(), model->eyes.end(), isSet)) request->eyelidRoom = arenaArray<float>(front_, numWeights);
    }
    const auto keep = [&](const auto& list) { return copyToArena(front_, list.data(), list.size()); };
    request->decals = prepared.decals.get();
    request->decalBinds = keep(prepared.decalBinds);
    makeRoomForPlacedDecals(request);
    request->numFlashlights = static_cast<int>(flashlights.size());
    request->flashlights = keep(flashlights);
    if (args.colorMeshes && (args.passes & kPassModel)) {
        const LodGeometry& geometry = model->lodGeometry[static_cast<size_t>(lod)];
        // One per group of the LOD: the engine's array holds a colour mesh per group of every LOD, numbered as buildStockTree does.
        ColorStream* colorStreams = arenaArray<ColorStream>(front_, geometry.groups.size());
        for (size_t g = 0; g < geometry.groups.size(); ++g) {
            const ColorMeshInfo& source = args.colorMeshes[geometry.groups[g].colorMeshId];
            new (&colorStreams[g]) ColorStream{source.mesh, source.lightmap, source.lightmapData, source.vertexOffsetInBytes, source.vertexCount};
        }
        request->colorStreams = colorStreams;
    }
    if (!prepared.glints.empty()) request->eyeGlints = keep(prepared.glints);
    request->slot = front_.reserveOrdered();

    if (const uint64_t frame = front_.recordingFrame(); model->lastUseFrame != frame) model->lastUseFrame = frame;
    if (prepared.decals) pins_.push_back({std::move(prepared.decals), model->lastUseFrame});
    ++draws_;

    if (mode_ == Mode::Inline) {
        SubStream* stream = front_.openSubStream(request->slot);
        recordDraw(*request, *stream);
        front_.closeSubStream(stream);
    } else {
        (openLast_ ? openLast_->next : openFirst_) = request;
        openLast_ = request;
        if (++openCount_ >= batchSize_) flush();
    }
    if (bound && args.leavesBound) front_.leaveBound(bound);
    return true;
}

// The recording job moves the vertices; the memory comes from the game thread, as the stream refers to it until the draw is carried out.
void StudioDrawer::makeRoomForPlacedDecals(DrawRequest* request) {
    if (!request->decals) return;
    const std::vector<ShownDecal>& shown = request->decals->shown;
    const bool flexed = request->flexWeights && std::any_of(shown.begin(), shown.end(), [](const ShownDecal& decal) { return !decal.mesh->flexDeltas.empty(); });
    if (request->model->numBones <= 1 && !flexed) return;
    size_t vertices = 0;
    for (const ShownDecal& decal : shown) vertices += decal.mesh->vertices.size();
    request->placedDecals = arenaArray<DynamicVertex>(front_, vertices);
}

static void recordBatch(RenderFront& front, DrawRequest* first) {
    for (DrawRequest* request = first; request;) {
        // Once its stream is closed the draw may be executed and the request's memory used again.
        DrawRequest* const next = request->next;
        SubStream* stream = front.openSubStream(request->slot);
        recordDraw(*request, *stream);
        front.closeSubStream(stream);
        request = next;
    }
}

StudioDrawer::StudioDrawer(RenderFront& front, JobSystem& jobs, Mode mode, size_t batchSize)
    : front_(front), recorder_(front, jobs, &recordBatch), mode_(mode), batchSize_(batchSize) {}

void StudioDrawer::setMode(Mode mode) {
    if (mode == mode_) return;
    flush();
    mode_ = mode;
}

void StudioDrawer::flush() {
    if (!openFirst_) return;
    openFirst_->batch.first = openFirst_;
    recorder_.push(&std::exchange(openFirst_, nullptr)->batch);
    openLast_ = nullptr;
    openCount_ = 0;
}

void StudioDrawer::releaseFinishedFrames(RetireList* retired) {
    const uint64_t completed = front_.completedFrame();
    std::erase_if(pins_, [completed](const Pinned& pin) { return pin.frame <= completed; });
    if (retired) retired->collect(completed);
}

void StudioDrawer::unload(StudioHardwareData* hardware, RetireList* retired) {
    HardwareModel* model = hardwareModelOf(hardware);
    if (!model) return;
    *hardware = StudioHardwareData{};
    // At the call, as stock's UnloadModel: frames in flight bind by token, and the material system ends them before it frees a material.
    model->releaseMaterials();
    retired->retire(std::unique_ptr<HardwareModel>(model), model->lastUseFrame);
}

}   // namespace sr
