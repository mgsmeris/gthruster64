#include "morph.h"

#include <algorithm>

namespace g64ms {

namespace {

constexpr const char* kAccumulatorName = "_rt_MorphAccumulator";
constexpr const char* kWeightName = "_rt_MorphWeight";
constexpr int kAccumulatorEdge = 512;
constexpr int kWeightEdge = 64;
constexpr float kTexelCenter = 0.5f;

int indexInList(const MorphList& list, const Morph* morph) {
    for (int i = 0; i < list.count; ++i)
        if (list.morphs[i] == morph) return i;
    return -1;
}

}   // namespace

Morph::~Morph() {
    manager_.addVertexBytes(-static_cast<std::ptrdiff_t>(accountedBytes_));
}

size_t Morph::vertexBytes() const {
    size_t bytes = 0;
    for (const auto& [id, vertices] : targets_) bytes += vertices.size() * sizeof(MorphVertexInfo);
    return bytes;
}

void Morph::Lock(float floatToFixedScale) {
    locked_ = true;
    scale_ = floatToFixedScale;
    targets_.clear();
}

void Morph::AddMorph(const MorphVertexInfo& info) {
    targets_[info.morphTargetId].push_back(info);
}

void Morph::Unlock() {
    for (auto& [id, vertices] : targets_)
        std::sort(vertices.begin(), vertices.end(),
                  [](const MorphVertexInfo& a, const MorphVertexInfo& b) { return a.vertexId < b.vertexId; });
    locked_ = false;
    const size_t bytes = vertexBytes();
    manager_.addVertexBytes(static_cast<std::ptrdiff_t>(bytes) - static_cast<std::ptrdiff_t>(accountedBytes_));
    accountedBytes_ = bytes;
}

void Morph::SelectInList(const MorphList& list) {
    manager_.host().setTileConstants(manager_.tileConstantsFor(list, *this));
}

MorphManager::~MorphManager() {
    FreeMaterials();
    FreeTargets();
}

void MorphManager::AllocateTargets() {
    if (!accumulator_) accumulator_ = host_.createRenderTarget(kAccumulatorName, kAccumulatorEdge, kAccumulatorEdge);
    if (!weight_) weight_ = host_.createRenderTarget(kWeightName, kWeightEdge, kWeightEdge);
}

void MorphManager::FreeTargets() {
    if (accumulator_) host_.destroyRenderTarget(accumulator_);
    if (weight_) host_.destroyRenderTarget(weight_);
    accumulator_ = nullptr;
    weight_ = nullptr;
}

void MorphManager::AllocateMaterials() {
    if (!materialsCreated_) materialsCreated_ = host_.createMaterials();
}

void MorphManager::FreeMaterials() {
    if (!materialsCreated_) return;
    host_.destroyMaterials();
    materialsCreated_ = false;
}

void MorphManager::DestroyMorph(IMorph* morph) {
    delete static_cast<Morph*>(morph);
}

void MorphManager::BeginAccumulation(MorphList* list) {
    list->count = 0;
    host_.beginPass(*list);
}

void MorphManager::EndAccumulation(MorphList* list) {
    host_.endPass(*list);
}

void MorphManager::AccumulateMorph(MorphList* list, IMorph* morph, int weightSet) {
    if (list->count >= MorphList::kMaxMorphs) {
        host_.warn("Attempted to morph too many meshes in a single model!\n");
        return;
    }
    Morph& target = *static_cast<Morph*>(morph);
    list->morphs[list->count++] = &target;
    if (!host_.accumulate(*list, target, weightSet)) --list->count;
}

// The tile of a morph is its position in the list; `index` selects a row of the tile for morphs that span
// several. The formulas are the stock ones (CMorphMgr slot 14).
bool MorphManager::GetTexCoord(MorphList* list, float* uv, IMorph* morph, int index) {
    const int position = indexInList(*list, static_cast<Morph*>(morph));
    if (position < 0 || !accumulator_) return false;
    const int row = position / kTilesPerRow;
    const int tile = index / kTileEdge;
    const float width = static_cast<float>(host_.textureWidth(accumulator_));
    const float height = static_cast<float>(host_.textureHeight(accumulator_));
    uv[0] = (static_cast<float>(row * kTileEdge + kTilesPerRow * tile) + kTexelCenter) / width;
    uv[1] = (static_cast<float>((position - kTilesPerRow * row - tile) * kTileEdge + index) + kTexelCenter) / height;
    return true;
}

MorphTileConstants MorphManager::tileConstantsFor(const MorphList& list, const Morph& morph) const {
    const int position = std::max(indexInList(list, &morph), 0);
    const int row = position / kTilesPerRow;
    return {row * kTileEdge, (position - kTilesPerRow * row) * kTileEdge, kTileEdge, kTileEdge, kTilesPerRow};
}

int MorphManager::hardwareMemoryBytes() {
    std::ptrdiff_t bytes = vertexBytes_;
    if (accumulator_) bytes += host_.textureBytes(accumulator_);
    if (weight_) bytes += host_.textureBytes(weight_);
    return static_cast<int>(bytes);
}

}   // namespace g64ms
