#include "morph.h"

#include <algorithm>
#include <cmath>

namespace g64ms {

namespace {

constexpr const char* kAccumulatorName = "_rt_MorphAccumulator";
constexpr const char* kWeightName = "_rt_MorphWeight";
constexpr int kAccumulatorEdge = 512;
constexpr int kWeightEdge = 64;
constexpr float kTexelCenter = 0.5f;

// A weight draws when one of its floats reaches this magnitude (stock 0x42D60).
constexpr float kActiveWeightThreshold = 0.001f;

// Deltas are stored as 16-bit integers around 0x7FFF: trunc(scale * delta) + 0x7FFF, clamped (stock writer 0x46CB0). The pixel
// shader turns a texel back into [-1, 1] and multiplies by kDeltaScaleNumerator / scale.
constexpr int kDeltaZero = 0x7FFF;
constexpr int kDeltaMax = 0xFFFE;
constexpr float kDeltaScaleNumerator = 32768.0f;
constexpr float kSideSpeedUnit = 255.0f;

constexpr int kMaxColumns = MorphManager::kTileEdge / MorphTextures::kFields;
constexpr int kTileVertices = kMaxColumns * MorphManager::kTileEdge;
constexpr int kMaxVertexId = kMaxColumns * MorphManager::kTallTileRows;   // 65536: every vertex a 16-bit index reaches

int indexInList(const MorphList& list, const Morph* morph) {
    for (int i = 0; i < list.count; ++i)
        if (list.morphs[i] == morph) return i;
    return -1;
}

uint16_t encodeDelta(float scale, float delta) {
    const int fixed = static_cast<int>(scale * delta) + kDeltaZero;
    return static_cast<uint16_t>(std::clamp(fixed, 0, kDeltaMax));
}

uint8_t encodeUnit(float unit) {
    return static_cast<uint8_t>(std::clamp(static_cast<int>(unit * kSideSpeedUnit), 0, 255));
}

bool weightDraws(const MorphWeight& weight) {
    return std::fabs(weight.current) >= kActiveWeightThreshold || std::fabs(weight.delayed) >= kActiveWeightThreshold ||
           std::fabs(weight.pair) >= kActiveWeightThreshold || std::fabs(weight.pairDelayed) >= kActiveWeightThreshold;
}

}   // namespace

Morph::~Morph() {
    manager_.host().releaseMorph(*this);
    manager_.addTextureBytes(-static_cast<std::ptrdiff_t>(accountedBytes_));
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
        std::stable_sort(vertices.begin(), vertices.end(),
                         [](const MorphVertexInfo& a, const MorphVertexInfo& b) { return a.vertexId < b.vertexId; });
    locked_ = false;
    buildTextures();
    ++revision_;
    const size_t bytes = textures_.bytes();
    manager_.addTextureBytes(static_cast<std::ptrdiff_t>(bytes) - static_cast<std::ptrdiff_t>(accountedBytes_));
    accountedBytes_ = bytes;
}

// The texels of target slot s, vertex v, field f sit at texelX/texelY; a run of consecutive vertices of one column is a
// rectangle of the delta texture and, with the same rows, of the accumulator tile.
void Morph::buildTextures() {
    textures_ = MorphTextures{};
    if (targets_.empty()) return;

    int highestVertex = 0;
    for (const auto& [id, vertices] : targets_)
        for (const MorphVertexInfo& vertex : vertices)
            if (vertex.vertexId < kMaxVertexId) highestVertex = std::max(highestVertex, vertex.vertexId);
    const int targetCount = static_cast<int>(targets_.size());

    MorphTextures& t = textures_;
    t.rows = highestVertex < kTileVertices ? MorphManager::kTileEdge : MorphManager::kTallTileRows;
    const int columns = highestVertex / t.rows + 1;
    t.blockWidth = MorphTextures::kFields * columns;
    t.blocksPerRow = std::clamp(MorphManager::kMaxTextureEdge / t.blockWidth, 1, targetCount);
    const int blockRows = (targetCount + t.blocksPerRow - 1) / t.blocksPerRow;
    t.deltaWidth = t.blocksPerRow * t.blockWidth;
    t.height = blockRows * t.rows;
    t.deltaScale = scale_ != 0.0f ? kDeltaScaleNumerator / scale_ : 0.0f;

    const size_t texels = static_cast<size_t>(t.deltaWidth) * static_cast<size_t>(t.height);
    t.delta.assign(texels * 4, static_cast<uint16_t>(kDeltaZero));
    const int sideSpeedWidth = t.sideSpeedWidth();
    t.sideSpeed.assign(static_cast<size_t>(sideSpeedWidth) * static_cast<size_t>(t.height) * 4, 0);
    for (size_t i = 0; i < t.sideSpeed.size(); i += 4) {
        t.sideSpeed[i + 1] = 255;   // full speed: the current weight
        t.sideSpeed[i + 3] = 255;
    }

    int slot = 0;
    for (const auto& [id, vertices] : targets_) {
        int previousVertex = -1;
        for (const MorphVertexInfo& vertex : vertices) {
            if (vertex.vertexId < 0 || vertex.vertexId >= kMaxVertexId) continue;   // stock: "Too many morph vertices!"
            const int column = vertex.vertexId / t.rows;
            const int row = vertex.vertexId % t.rows;
            const int y = t.texelY(slot, row);

            uint16_t* position = &t.delta[(static_cast<size_t>(y) * t.deltaWidth + t.texelX(slot, column, 0)) * 4];
            if (format_ & kMorphPosition)
                for (int axis = 0; axis < 3; ++axis) position[axis] = encodeDelta(scale_, vertex.positionDelta[axis]);
            if (format_ & kMorphWrinkle) position[3] = encodeDelta(scale_, vertex.wrinkleDelta);
            uint16_t* normal = &t.delta[(static_cast<size_t>(y) * t.deltaWidth + t.texelX(slot, column, 1)) * 4];
            if (format_ & kMorphNormal)
                for (int axis = 0; axis < 3; ++axis) normal[axis] = encodeDelta(scale_, vertex.normalDelta[axis]);

            uint8_t* sideSpeed = &t.sideSpeed[(static_cast<size_t>(y) * sideSpeedWidth + (t.texelX(slot, column, 0) / MorphTextures::kFields)) * 4];
            if (format_ & kMorphSide) sideSpeed[0] = encodeUnit(vertex.side);
            if (format_ & kMorphSpeed) sideSpeed[1] = encodeUnit(vertex.speed);

            const bool continues = !t.runs.empty() && t.runs.back().targetSlot == slot && t.runs.back().column == column &&
                                   previousVertex >= 0 && vertex.vertexId == previousVertex + 1 &&
                                   t.runs.back().firstRow + t.runs.back().rowCount == row;
            if (vertex.vertexId == previousVertex) continue;   // a repeated vertex rewrote its texels
            if (continues) ++t.runs.back().rowCount;
            else t.runs.push_back({id, slot, column, row, 1});
            previousVertex = vertex.vertexId;
        }
        ++slot;
    }
}

bool Morph::hasActiveTarget(std::span<const MorphWeight> weights) const {
    const int limit = targets_.empty() ? 0 : targets_.rbegin()->first + 1;
    const int count = std::min(static_cast<int>(weights.size()), limit);
    for (int i = 0; i < count; ++i)
        if (weightDraws(weights[static_cast<size_t>(i)]) && targets_.count(i)) return true;
    return false;
}

void Morph::collectActiveTargets(std::span<const MorphWeight> weights, std::vector<int>& active) const {
    active.clear();
    const int limit = targets_.empty() ? 0 : targets_.rbegin()->first + 1;
    const int count = std::min(static_cast<int>(weights.size()), limit);
    for (int i = 0; i < count; ++i)
        if (weightDraws(weights[static_cast<size_t>(i)]) && targets_.count(i)) active.push_back(i);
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

void MorphManager::DestroyMorph(GmodMorph* morph) {
    delete static_cast<Morph*>(morph);
}

void MorphManager::BeginAccumulation(MorphList* list) {
    list->count = 0;
    for (std::vector<int>& targets : active_) targets.clear();
    host_.beginPass(*list);
}

void MorphManager::EndAccumulation(MorphList* list) {
    host_.endPass(*list, active_);
}

void MorphManager::AccumulateMorph(MorphList* list, GmodMorph* morph, int weightCount, const MorphWeight* weights) {
    Morph& target = *static_cast<Morph*>(morph);
    if (!hasRoom(*list, target)) {
        host_.warn("Attempted to morph too many meshes in a single model!\n");
        return;
    }
    const std::span<const MorphWeight> all(weights, static_cast<size_t>(std::max(weightCount, 0)));
    std::vector<int>& active = active_[static_cast<size_t>(list->count)];
    target.collectActiveTargets(all, active);
    if (active.empty()) return;
    if (!host_.drawWeights(list->count, target, all, active)) return;
    list->morphs[list->count++] = &target;
}

bool MorphManager::wouldJoin(const MorphList& list, const Morph& morph, std::span<const MorphWeight> weights) {
    return hasRoom(list, morph) && morph.hasActiveTarget(weights);
}

bool MorphManager::hasRoom(const MorphList& list, const Morph& morph) {
    if (list.count == 0) return true;
    return list.count < MorphList::kMaxMorphs && morph.textures().rows != kTallTileRows && list.morphs[0]->textures().rows != kTallTileRows;
}

void MorphManager::tileOrigin(int position, int tileEdge, int& x, int& y) {
    x = (position / kTilesPerRow) * tileEdge;
    y = (position % kTilesPerRow) * tileEdge;
}

// The tile of a morph is its position in the list; `index` selects a row of the tile for morphs that span
// several. The formulas are the stock ones (CMorphMgr slot 14).
bool MorphManager::GetTexCoord(MorphList* list, float* uv, GmodMorph* morph, int index) {
    const Morph& target = *static_cast<Morph*>(morph);
    const int position = indexInList(*list, &target);
    if (position < 0 || !accumulator_) return false;
    const int row = position / kTilesPerRow;
    const int rows = target.textures().rows;
    const int column = index / rows;
    const float width = static_cast<float>(host_.textureWidth(accumulator_));
    const float height = static_cast<float>(host_.textureHeight(accumulator_));
    uv[0] = (static_cast<float>(row * kTileEdge + MorphTextures::kFields * column) + kTexelCenter) / width;
    uv[1] = (static_cast<float>((position - kTilesPerRow * row) * kTileEdge + index - column * rows) + kTexelCenter) / height;
    return true;
}

MorphTileConstants MorphManager::tileConstantsFor(const MorphList& list, const Morph& morph) const {
    const int position = std::max(indexInList(list, &morph), 0);
    int x = 0, y = 0;
    tileOrigin(position, kTileEdge, x, y);
    return {x, y, kTileEdge, morph.textures().rows, MorphTextures::kFields};
}

int MorphManager::hardwareMemoryBytes() {
    std::ptrdiff_t bytes = textureBytes_;
    if (accumulator_) bytes += host_.textureBytes(accumulator_);
    if (weight_) bytes += host_.textureBytes(weight_);
    return static_cast<int>(bytes);
}

}   // namespace g64ms
