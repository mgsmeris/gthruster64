#include "draw_request.h"

#include <algorithm>
#include <cstring>
#include <new>

namespace sr {

namespace {

template <class T>
T* arenaArray(RenderFront& front, size_t count) {
    return count ? static_cast<T*>(front.allocFrameData(sizeof(T) * count, alignof(T) < 16 ? 16 : alignof(T))) : nullptr;
}

template <class T>
const T* copyToArena(RenderFront& front, const T* source, size_t count) {
    T* copy = arenaArray<T>(front, count);
    if (count) std::memcpy(copy, source, sizeof(T) * count);
    return copy;
}

// Which bone map the sub-stream currently holds: none set yet means the identity.
constexpr uint32_t kIdentityMap = 0xFFFFFFFFu;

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

}   // namespace

void recordDraw(const DrawRequest& request, SubStream& stream) {
    const HardwareModel& model = *request.model;
    const LodGeometry& geometry = model.lodGeometry[static_cast<size_t>(request.lod)];

    const float modulation[4] = {request.context->color[0], request.context->color[1], request.context->color[2], request.context->alpha};
    stream.setColorModulation(modulation);
    const bool skinned = model.numBones > 1;
    if (!skinned) {
        if (request.numBones > 0) stream.setModelMatrix(request.bones[0]);
        stream.setNumBoneWeights(0);
    } else {
        stream.setBonePalette(request.bones, request.numBones);
    }

    uint32_t currentMap = kIdentityMap;
    int currentWeights = -1;
    for (int b = 0; b < request.numBinds; ++b) {
        if (!request.binds[b]) continue;
        stream.bind(request.binds[b]);
        const MeshSpan& span = geometry.meshes[request.meshIds[b]];
        for (uint32_t g = span.firstGroup; g < span.firstGroup + span.numGroups; ++g) {
            const HwGroup& group = geometry.groups[g];
            const GeometryHandle handle = geometry.geometries[group.geometry];
            if (request.flexWeights && (group.flags & kGroupFlexed) && group.numFlexDeltas) recordGroupMorph(request, geometry, group, g, handle, stream);
            for (uint32_t r = 0; r < group.numRanges; ++r) {
                const HwRange& range = geometry.ranges[group.firstRange + r];
                if (skinned) {
                    if (range.weightClass != currentWeights) {
                        currentWeights = range.weightClass;
                        stream.setNumBoneWeights(currentWeights);
                    }
                    const BonePalette* palette = range.palette == kNoPalette ? nullptr : &model.palettes[range.palette];
                    const uint32_t wanted = !palette || palette->identity ? kIdentityMap : range.palette;
                    if (wanted != currentMap) {
                        currentMap = wanted;
                        if (wanted == kIdentityMap) stream.setBoneMap(nullptr, 0);
                        else stream.setBoneMap(palette->bones.data(), static_cast<int>(palette->bones.size()));
                    }
                }
                stream.drawGeometry(handle, range.baseVertex, range.firstIndex, range.indexCount);
            }
        }
    }
}

void RetireList::retire(std::unique_ptr<HardwareModel> model, uint64_t lastUseFrame) {
    retired_.push_back({std::move(model), lastUseFrame});
}

size_t RetireList::collect(uint64_t completedFrame) {
    const size_t before = retired_.size();
    std::erase_if(retired_, [completedFrame](const Entry& entry) { return entry.model->framePins == 0 && entry.lastUseFrame <= completedFrame; });
    return before - retired_.size();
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

    // The material of every mesh the body and skin show, in draw order; proxies run here, on the game thread.
    std::vector<BindToken> binds;
    std::vector<uint32_t> meshIds;
    for (size_t part = 0; part < model->body.bodyParts.size(); ++part) {
        const ModelSpan* span = model->body.selectModel(part, args.body);
        if (!span) continue;
        for (uint32_t mesh = span->firstMesh; mesh < span->firstMesh + span->numMeshes; ++mesh) {
            if (geometry.meshes[mesh].numGroups == 0) continue;
            const HwGroup& first = geometry.groups[geometry.meshes[mesh].firstGroup];
            const int texture = model->body.textureOf(args.skin, first.textureSlot);
            void* own = static_cast<size_t>(texture) < model->materials.size() ? model->materials[static_cast<size_t>(texture)] : nullptr;
            void* chosen = block->overrides.pick(texture, own);
            binds.push_back(chosen ? front_.prepareBind(chosen, args.proxyData) : BindToken{});
            meshIds.push_back(mesh);
        }
    }

    auto* request = new (front_.allocFrameData(sizeof(DrawRequest), 16)) DrawRequest();
    request->model = model;
    request->context = block;
    request->lod = lod;
    request->numBones = args.numBones;
    request->bones = copyToArena(front_, args.bones, static_cast<size_t>(args.numBones));
    request->numFlexWeights = args.flexWeights ? args.numFlexWeights : 0;
    request->flexWeights = args.flexWeights ? copyToArena(front_, args.flexWeights, static_cast<size_t>(args.numFlexWeights)) : nullptr;
    request->flexDelayedWeights = args.flexWeights ? copyToArena(front_, args.flexDelayedWeights ? args.flexDelayedWeights : args.flexWeights, static_cast<size_t>(args.numFlexWeights)) : nullptr;
    request->numBinds = static_cast<int>(binds.size());
    request->binds = copyToArena(front_, binds.data(), binds.size());
    request->meshIds = copyToArena(front_, meshIds.data(), meshIds.size());
    request->slot = front_.reserveOrdered();

    ++model->framePins;
    model->lastUseFrame = front_.recordingFrame();
    pins_.push_back({model, front_.recordingFrame()});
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
