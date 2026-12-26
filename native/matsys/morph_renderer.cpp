#include "morph_renderer.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <xmmintrin.h>
#include <emmintrin.h>

#include "materialsystem/imesh.h"

#include "diag.h"

namespace g64ms {

namespace {

constexpr const char* kWeightMaterialName = "g64/morphweight";
constexpr const char* kWeightTargetName = "_rt_MorphWeight";
constexpr const char* kRenderTargetGroup = "RenderTargets";
constexpr const char* kMorphTextureGroup = "Morph Targets";

// RenderTargetSizeMode_t LITERAL, ImageFormat IMAGE_FORMAT_RGBA16161616F, MaterialRenderTargetDepth_t NONE. Stock's OFFSCREEN size is halved until
// it fits the back buffer, which leaves only the first tile of the accumulator in a window less than 512 pixels high.
constexpr int kSizeLiteral = 8;
constexpr int kFormatRgba16F = 24;
constexpr int kFormatRgba16 = 25;
constexpr int kFormatRgba8 = 0;
constexpr int kDepthNone = 2;
constexpr uint32_t kAccumulatorTextureFlags = 0x402030d;
constexpr uint32_t kWeightTextureFlags = 0x2030d;
// Point sampled, clamped, no mips, no LOD, the flags the stock morph textures carry.
constexpr uint32_t kDataTextureFlags = 0x6030d;
constexpr int kBytesPerTexelRgba16 = 8;

// Integer rendering parameters the accumulate shaders read, as the stock CMorph sets them.
constexpr int kParmMorphRowOffset = 1;
constexpr int kParmMorphColumnOffset = 2;
constexpr int kParmMorphTileWidth = 3;
constexpr int kParmMorphTileHeight = 4;
constexpr int kParmMorphFieldCount = 5;
constexpr int kParmWeightX = 6;
constexpr int kParmWeightY = 7;
constexpr int kParmWeightWidth = 8;
constexpr int kParmWeightHeight = 9;

// The shader API puts a vertex half a pixel right and down, the D3D9 convention. A rectangle with its edges on pixel centres
// (integer coordinates in D3D9) leaves the pixel on each edge to the rasteriser's tie rule, which differs between the APIs, so
// the rectangles take the half pixel off and have their edges on pixel boundaries.
constexpr float kHalfPixel = 0.5f;

constexpr int kQuadCorners = 4;
constexpr int kQuadIndices = 6;
constexpr int kRunsPerDraw = 1024;
static_assert(kRunsPerDraw * kQuadCorners <= 0xFFFF, "the indices of a draw have 16 bits");

template <class T>
T* element(T* stream, int stride, int vertex) {
    return reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(stream) + static_cast<size_t>(stride) * static_cast<size_t>(vertex));
}

void writeTexCoord(MeshDesc_t& desc, int set, int vertex, std::initializer_list<float> values) {
    if (!desc.m_pTexCoord[set]) return;
    float* coord = element(desc.m_pTexCoord[set], desc.m_VertexSize_TexCoord[set], vertex);
    int i = 0;
    for (const float value : values) coord[i++] = value;
}

std::string texturesName(int id, const char* kind) {
    char name[64];
    std::snprintf(name, sizeof name, "__morphtarget[%d]: %s", id, kind);
    return name;
}

}   // namespace

struct MorphRenderer::Gpu final : MorphGpuResources {
    Gpu(MorphRenderer& owner_, int id_) : owner(owner_), id(id_) {}
    ~Gpu() override {
        if (material) {
            material->DecrementReferenceCount();
            owner.materials_.destroy(material);
        }
        if (delta) owner.textures_.services().release(delta);
        if (sideSpeed) owner.textures_.services().release(sideSpeed);
    }

    MorphRenderer& owner;
    int id;
    uint32_t revision = 0;
    bool built = false;
    bool uploaded = false;   // the textures have their contents
    ITexture* delta = nullptr;
    ITexture* sideSpeed = nullptr;
    Material* material = nullptr;
};

MorphRenderer::MorphRenderer(RenderContext& context, TextureStack& textures, MaterialDict& materials)
    : context_(context), textures_(textures), materials_(materials) {}

void* MorphRenderer::createRenderTarget(const char* name, int width, int height) {
    const bool weights = std::strcmp(name, kWeightTargetName) == 0;
    RenderTargetRequest request;
    request.width = width;
    request.height = height;
    request.sizeMode = kSizeLiteral;
    request.format = kFormatRgba16F;
    request.depthMode = kDepthNone;
    request.textureFlags = weights ? kWeightTextureFlags : kAccumulatorTextureFlags;
    ITexture* texture = textures_.createRenderTarget(name, kRenderTargetGroup, request);
    (weights ? weightTarget_ : accumulatorTarget_) = texture;
    return texture;
}

void MorphRenderer::destroyRenderTarget(void* target) {
    if (!target) return;
    if (target == weightTarget_) weightTarget_ = nullptr;
    if (target == accumulatorTarget_) accumulatorTarget_ = nullptr;
    textures_.services().release(static_cast<ITexture*>(target));
}

int MorphRenderer::textureWidth(void* target) {
    int width = 0, height = 0;
    textures_.services().actualSize(static_cast<ITexture*>(target), width, height);
    return width;
}

int MorphRenderer::textureHeight(void* target) {
    int width = 0, height = 0;
    textures_.services().actualSize(static_cast<ITexture*>(target), width, height);
    return height;
}

int MorphRenderer::textureBytes(void* target) {
    return textureWidth(target) * textureHeight(target) * kBytesPerTexelRgba16;
}

bool MorphRenderer::createMaterials() {
    static const char kText[] = "\"MorphWeight\"\n{\n\t\"$model\" \"1\"\n\t\"$nocull\" \"1\"\n\t\"$ignorez\" \"1\"\n}\n";
    auto source = std::make_unique<VmtDoc>();
    source->parseOwned(std::vector<char>(kText, kText + sizeof kText - 1));
    weightMaterial_ = materials_.create(kWeightMaterialName, std::move(source));
    if (!weightMaterial_) return false;
    weightMaterial_->IncrementReferenceCount();
    return true;
}

void MorphRenderer::destroyMaterials() {
    if (!weightMaterial_) return;
    weightMaterial_->DecrementReferenceCount();
    materials_.destroy(weightMaterial_);
    weightMaterial_ = nullptr;
}

void MorphRenderer::warn(const char* text) { Warn("%s", text); }

void MorphRenderer::setTileConstants(const MorphTileConstants& constants) {
    context_.SetIntRenderingParameter(kParmMorphRowOffset, constants.rowOffset);
    context_.SetIntRenderingParameter(kParmMorphColumnOffset, constants.columnOffset);
    context_.SetIntRenderingParameter(kParmMorphTileWidth, constants.tileWidth);
    context_.SetIntRenderingParameter(kParmMorphTileHeight, constants.tileHeight);
    context_.SetIntRenderingParameter(kParmMorphFieldCount, constants.fieldCount);
}

void MorphRenderer::saveState() {
    saved_.material = context_.immediate().currentMaterial();
    saved_.bound = context_.immediate().boundMaterial();
    saved_.numBones = context_.GetCurrentNumBones();
    saved_.flashlight = context_.GetFlashlightMode();
    saved_.heightClip = context_.GetHeightClipMode();
    context_.SetHeightClipMode(MATERIAL_HEIGHTCLIPMODE_DISABLE);
    context_.SetNumBoneWeights(0);
    context_.SetFlashlightMode(false);
    saved_.clipping = context_.EnableClipping(false);
}

void MorphRenderer::restoreState() {
    if (saved_.material) context_.immediate().bind(*saved_.material, saved_.bound);
    context_.SetNumBoneWeights(saved_.numBones);
    context_.SetHeightClipMode(saved_.heightClip);
    context_.EnableClipping(saved_.clipping);
    context_.SetFlashlightMode(saved_.flashlight);
}

void MorphRenderer::beginPass(MorphList&) {
    weightPoints_.clear();
    saveState();
    if (weightTarget_) context_.PushRenderTargetAndViewport(static_cast<ITexture*>(weightTarget_));
}

bool MorphRenderer::drawWeights(int position, Morph&, std::span<const MorphWeight> weights, std::span<const int> activeTargets) {
    if (!weightMaterial_ || !weightTarget_ || activeTargets.empty()) return false;
    int originX = 0, originY = 0;
    MorphManager::tileOrigin(position, MorphManager::kWeightTileEdge, originX, originY);
    for (const int target : activeTargets) {
        const int column = target / MorphManager::kWeightTileEdge;
        const int row = target - column * MorphManager::kWeightTileEdge;
        weightPoints_.push_back({static_cast<float>(column + originX), static_cast<float>(row + originY), weights[static_cast<size_t>(target)]});
    }
    return true;
}

// The weights of all morphs of the pass: each has a tile of its own, so one draw writes them.
void MorphRenderer::drawWeightPoints() {
    if (weightPoints_.empty()) return;
    context_.immediate().bind(*weightMaterial_);
    IMesh* mesh = context_.immediate().dynamicMesh();
    if (!mesh) return;
    const float width = static_cast<float>(textureWidth(weightTarget_));
    const float height = static_cast<float>(textureHeight(weightTarget_));
    const int count = static_cast<int>(weightPoints_.size());
    mesh->SetPrimitiveType(MATERIAL_POINTS);
    MeshDesc_t desc;
    mesh->LockMesh(count, 0, desc);
    for (int i = 0; i < count; ++i) {
        const WeightPoint& point = weightPoints_[static_cast<size_t>(i)];
        // No texel centre: the half-pixel offset of the vertex stage puts the point on the pixel.
        writeTexCoord(desc, 0, i, {point.x / width, point.y / height});
        writeTexCoord(desc, 1, i, {point.weight.current, point.weight.delayed, point.weight.pair, point.weight.pairDelayed});
    }
    mesh->UnlockMesh(count, 0, desc);
    mesh->Draw();
}

bool MorphRenderer::ensureGpu(Morph& morph) {
    auto& slot = morph.gpu();
    if (!slot) slot = std::make_unique<Gpu>(*this, nextMorphId_++);
    Gpu& gpu = static_cast<Gpu&>(*slot);
    const MorphTextures& data = morph.textures();
    if (data.runs.empty()) return false;
    if (gpu.built && gpu.revision == morph.revision()) return true;

    if (gpu.material) {
        gpu.material->DecrementReferenceCount();
        materials_.destroy(gpu.material);
        gpu.material = nullptr;
    }
    if (gpu.delta) textures_.services().release(gpu.delta);
    if (gpu.sideSpeed) textures_.services().release(gpu.sideSpeed);
    gpu.delta = gpu.sideSpeed = nullptr;
    gpu.built = gpu.uploaded = false;

    // A texture of the same name from an earlier build is gone with the release above; a revision makes a new name.
    const std::string deltaName = texturesName(gpu.id * 1000 + static_cast<int>(morph.revision()), "pos/norm");
    const std::string sideName = texturesName(gpu.id * 1000 + static_cast<int>(morph.revision()), "side/speed");
    gpu.delta = textures_.createFromBits(deltaName.c_str(), kMorphTextureGroup, data.deltaWidth, data.height, 1, kFormatRgba16,
                                         reinterpret_cast<const uint8_t*>(data.delta.data()), data.delta.size() * sizeof(uint16_t),
                                         kDataTextureFlags);
    gpu.sideSpeed = textures_.createFromBits(sideName.c_str(), kMorphTextureGroup, data.sideSpeedWidth(), data.height, 1, kFormatRgba8,
                                             data.sideSpeed.data(), data.sideSpeed.size(), kDataTextureFlags);
    if (!gpu.delta || !gpu.sideSpeed) return false;

    char text[512];
    const int length = std::snprintf(text, sizeof text,
                                     "\"MorphAccumulate\"\n{\n\t\"$nocull\" \"1\"\n\t\"$deltascale\" \"%.9g\"\n\t\"$delta\" \"%s\"\n"
                                     "\t\"$sidespeed\" \"%s\"\n\t\"$dimensions\" \"[%d %d %d]\"\n}\n",
                                     data.deltaScale, deltaName.c_str(), sideName.c_str(), data.blockWidth / MorphTextures::kFields,
                                     data.rows, MorphTextures::kFields);
    auto source = std::make_unique<VmtDoc>();
    source->parseOwned(std::vector<char>(text, text + length));
    const std::string materialName = "g64/accumulatemorph" + std::to_string(gpu.id) + "_" + std::to_string(morph.revision());
    gpu.material = materials_.create(materialName, std::move(source));
    if (!gpu.material) return false;
    gpu.material->IncrementReferenceCount();
    gpu.revision = morph.revision();
    gpu.built = true;
    return true;
}

void MorphRenderer::drawMorph(int position, Morph& morph, std::span<const int> active) {
    if (!ensureGpu(morph)) return;
    Gpu& gpu = static_cast<Gpu&>(*morph.gpu());
    // A morph drawn in the frame it was made in: without them the model would show its face unflexed for that frame.
    if (!gpu.uploaded) {
        gpu.material->Precache();
        textures_.finishUploads(gpu.delta);
        textures_.finishUploads(gpu.sideSpeed);
        gpu.uploaded = true;
    }
    const MorphTextures& data = morph.textures();

    int weightX = 0, weightY = 0;
    MorphManager::tileOrigin(position, MorphManager::kWeightTileEdge, weightX, weightY);
    context_.SetIntRenderingParameter(kParmWeightX, weightX);
    context_.SetIntRenderingParameter(kParmWeightY, weightY);
    context_.SetIntRenderingParameter(kParmWeightWidth, MorphManager::kWeightTileEdge);
    context_.SetIntRenderingParameter(kParmWeightHeight, MorphManager::kWeightTileEdge);
    int tileX = 0, tileY = 0;
    MorphManager::tileOrigin(position, MorphManager::kTileEdge, tileX, tileY);
    context_.Viewport(tileX, tileY, MorphManager::kTileEdge, data.rows);
    context_.immediate().bind(*gpu.material);

    const float deltaWidth = static_cast<float>(data.deltaWidth);
    const float height = static_cast<float>(data.height);
    const float tileWidth = static_cast<float>(MorphManager::kTileEdge);
    const float tileHeight = static_cast<float>(data.rows);
    // The runs lie in the order of their targets, as the active ones do.
    activeRuns_.clear();
    auto run = data.runs.begin();
    for (const int target : active) {
        run = std::lower_bound(run, data.runs.end(), target, [](const MorphRun& r, int id) { return r.targetId < id; });
        for (; run != data.runs.end() && run->targetId == target; ++run) activeRuns_.push_back(&*run);
    }
    const __m128 scale = _mm_setr_ps(deltaWidth, height, tileWidth, tileHeight);
    const __m128 offset = _mm_setr_ps(0.0f, 0.0f, kHalfPixel, kHalfPixel);
    for (size_t first = 0; first < activeRuns_.size(); first += kRunsPerDraw) {
        const std::span<const MorphRun* const> batch = std::span(activeRuns_).subspan(first, (std::min)(activeRuns_.size() - first, static_cast<size_t>(kRunsPerDraw)));
        const int runCount = static_cast<int>(batch.size());
        const int vertexCount = runCount * kQuadCorners;
        const int indexCount = runCount * kQuadIndices;

        IMesh* mesh = context_.immediate().dynamicMesh();
        if (!mesh) return;
        mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
        MeshDesc_t desc;
        mesh->LockMesh(vertexCount, indexCount, desc);
        float* const coords = desc.m_pTexCoord[0];
        float* const targets = desc.m_pTexCoord[1];
        for (int i = 0; i < runCount; ++i) {
            const MorphRun& run = *batch[static_cast<size_t>(i)];
            const int left = data.texelX(run.targetSlot, run.column, 0);
            const int top = data.texelY(run.targetSlot, run.firstRow);
            const int dstLeft = MorphTextures::kFields * run.column;
            for (int corner = 0; corner < kQuadCorners; ++corner) {
                const int dx = (corner & 1) * MorphTextures::kFields;
                const int dy = (corner >> 1) * run.rowCount;
                const int vertex = i * kQuadCorners + corner;
                // The place in the delta texture, then the one in the tile.
                const __m128 place = _mm_cvtepi32_ps(_mm_setr_epi32(left + dx, top + dy, dstLeft + dx, run.firstRow + dy));
                if (coords) _mm_storeu_ps(element(coords, desc.m_VertexSize_TexCoord[0], vertex), _mm_div_ps(_mm_sub_ps(place, offset), scale));
                if (targets) _mm_storeu_ps(element(targets, desc.m_VertexSize_TexCoord[1], vertex), _mm_set_ss(static_cast<float>(run.targetId)));
            }
            const unsigned short first = static_cast<unsigned short>(desc.m_nFirstVertex + i * kQuadCorners);
            static constexpr unsigned short kTriangles[kQuadIndices] = {0, 2, 1, 1, 2, 3};
            for (int k = 0; k < kQuadIndices; ++k) desc.m_pIndices[i * kQuadIndices + k] = static_cast<unsigned short>(first + kTriangles[k]);
        }
        mesh->UnlockMesh(vertexCount, indexCount, desc);
        mesh->Draw();
    }
}

void MorphRenderer::endPass(MorphList& list, const MorphActiveTargets& active) {
    drawWeightPoints();
    if (weightTarget_) context_.PopRenderTargetAndViewport();
    if (list.count > 0 && accumulatorTarget_) {
        context_.PushRenderTargetAndViewport(static_cast<ITexture*>(accumulatorTarget_));
        context_.ClearColor4ub(0, 0, 0, 0);
        context_.ClearBuffers(true, false, false);
        for (int position = 0; position < list.count; ++position)
            drawMorph(position, *list.morphs[position], active[static_cast<size_t>(position)]);
        context_.PopRenderTargetAndViewport();
    }
    restoreState();
}

void MorphRenderer::prepareMorph(Morph& morph) {
    if (ensureGpu(morph)) static_cast<Gpu&>(*morph.gpu()).material->Precache();
}

void MorphRenderer::releaseMorph(Morph& morph) { morph.gpu().reset(); }

}   // namespace g64ms
