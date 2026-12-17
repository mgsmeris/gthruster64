#include "triangles.h"

#include "decal_triangles.h"
#include "vertex_source.h"

#include <algorithm>
#include <cstring>
#include <limits>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace sr {

namespace {

constexpr int64_t kVvdVertexBytes = sizeof(VvdVertex);
constexpr size_t kAllocSlot = 1, kReallocSlot = 3, kFreeSlot = 5;
constexpr uint32_t kHeaderStaticProp = 0x10;                   // STUDIOHDR_FLAGS_STATIC_PROP: only the first bone is posed
constexpr uint32_t kBoneUsedByVertexLod0 = 0x400;              // BONE_USED_BY_VERTEX_LOD0; one bit per LOD above it
constexpr int64_t kBoneStride = 216, kBonePoseToBoneOffset = 0x60, kBoneFlagsOffset = 0xA0;   // mstudiobone_t
constexpr int kLastLodOfHeader = -2;                           // DrawModelInfo::m_Lod: the model's last LOD

// CUtlMemory's growth for `requestedCount` items (UtlMemory_CalcNewAllocationCount, stock 0x1800042B0): a vector that has nothing gets
// the request, or a cache line's worth when that is more; one that has too little doubles.
int newAllocationCount(int allocationCount, int growSize, int requestedCount, int itemSize) {
    if (growSize != 0) return ((requestedCount - 1) / growSize + 1) * growSize;
    if (allocationCount == 0) return std::max((31 + itemSize) / itemSize, requestedCount);
    while (allocationCount < requestedCount) allocationCount *= 2;
    return allocationCount;
}

// Makes room for `count` more elements and counts them in (CUtlVector::GrowVector). The new elements are not initialised.
bool growVector(UtlVectorLayout* vector, int count, int itemSize, const EngineAllocator& memory) {
    const int needed = vector->size + count;
    if (needed > vector->allocationCount) {
        if (vector->growSize < 0) return false;
        const int allocationCount = newAllocationCount(vector->allocationCount, vector->growSize, needed, itemSize);
        const size_t bytes = static_cast<size_t>(allocationCount) * static_cast<size_t>(itemSize);
        void* block = vector->memory ? memory.realloc(vector->memory, bytes) : memory.alloc(bytes);
        if (!block) return false;
        vector->memory = block;
        vector->allocationCount = allocationCount;
    }
    vector->size = needed;
    vector->elements = vector->memory;
    return true;
}

// CUtlVector::Purge: the memory goes back to the allocator.
void purgeVector(UtlVectorLayout* vector, const EngineAllocator& memory) {
    vector->size = 0;
    if (vector->growSize >= 0) {
        if (vector->memory) memory.free(vector->memory);
        vector->memory = nullptr;
        vector->allocationCount = 0;
    }
    vector->elements = vector->memory;
}

// CUtlVector::RemoveAll of the batches: their own vectors are purged, the vector's memory stays for the next call.
void clearBatches(UtlVectorLayout* batches, const EngineAllocator& memory) {
    TrianglesBatch* elements = static_cast<TrianglesBatch*>(batches->memory);
    for (int i = batches->size - 1; i >= 0; --i) {
        purgeVector(&elements[i].indices, memory);
        purgeVector(&elements[i].vertices, memory);
    }
    batches->size = 0;
}

// The pose-to-world matrices of the bones the LOD's vertices use (stock 0x1800043F0): the bone's world matrix times its pose-to-bone.
BoneMatrix concatTransforms(const BoneMatrix& a, const BoneMatrix& b) {
    BoneMatrix out;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 4; ++c) out.m[r][c] = ((a.m[r][2] * b.m[2][c] + a.m[r][1] * b.m[1][c]) + a.m[r][0] * b.m[0][c]) + (c == 3 ? a.m[r][3] : 0.0f);
    return out;
}

void computePoseToWorld(const MdlView& mdl, uint32_t boneMask, const BoneMatrix* boneToWorld, BoneMatrix* poseToWorld) {
    const MdlHeader& header = mdl.header();
    if (header.flags & kHeaderStaticProp) {
        poseToWorld[0] = boneToWorld[0];
        return;
    }
    const int count = std::min(header.numBones, kMaxStudioBones);
    for (int bone = 0; bone < count; ++bone) {
        const int64_t record = int64_t{header.boneIndex} + int64_t{bone} * kBoneStride;
        const uint8_t* flags = mdl.bytes().array<uint8_t>(record + kBoneFlagsOffset, sizeof(int32_t));
        const uint8_t* poseToBone = mdl.bytes().array<uint8_t>(record + kBonePoseToBoneOffset, sizeof(BoneMatrix));
        int32_t boneFlags;
        BoneMatrix matrix;
        if (!flags || !poseToBone) return;
        std::memcpy(&boneFlags, flags, sizeof boneFlags);
        std::memcpy(&matrix, poseToBone, sizeof matrix);
        if (static_cast<uint32_t>(boneFlags) & boneMask) poseToWorld[bone] = concatTransforms(boneToWorld[bone], matrix);
    }
}

}   // namespace

bool EngineAllocator::attach() {
    HMODULE tier0 = GetModuleHandleW(L"tier0.dll");
    void*** variable = tier0 ? reinterpret_cast<void***>(GetProcAddress(tier0, "g_pMemAlloc")) : nullptr;
    if (!variable || !*variable) return false;
    object_ = *variable;
    vtable_ = *static_cast<void***>(object_);
    return true;
}

void* EngineAllocator::alloc(size_t bytes) const { return reinterpret_cast<void* (*)(void*, size_t)>(vtable_[kAllocSlot])(object_, bytes); }
void* EngineAllocator::realloc(void* block, size_t bytes) const { return reinterpret_cast<void* (*)(void*, void*, size_t)>(vtable_[kReallocSlot])(object_, block, bytes); }
void EngineAllocator::free(void* block) const { reinterpret_cast<void (*)(void*, void*)>(vtable_[kFreeSlot])(object_, block); }

int trianglesLod(const TrianglesQuery& query) {
    int lod;
    if (query.lod == kLastLodOfHeader) lod = query.numLods - 1;
    else if (query.lod < 0) lod = 0;
    else lod = std::min(query.lod, query.numLods - 1);
    return std::max(lod, query.rootLod);
}

bool buildTriangleGeometry(const MdlView& mdl, const VvdView& vvd, const VtxView& vtx, TriangleGeometry* out, std::string* error) {
    VertexSource source;
    if (!source.open(vvd, error)) return false;
    const MdlHeader& header = mdl.header();
    const int numLods = vtx.header().numLods;
    out->meshes.clear();
    int meshId = 0;
    for (int b = 0; b < header.numBodyParts; ++b) {
        const MdlBodyPart* bodyPart = mdl.bodyPart(b);
        if (!bodyPart) return (*error = "body part " + std::to_string(b) + " does not fit", false);
        const VtxBodyPart* vtxBodyPart = vtx.bodyPart(b);
        for (int m = 0; m < bodyPart->numModels; ++m) {
            const MdlModel* model = mdl.model(*bodyPart, m);
            const VtxModel* vtxModel = vtxBodyPart ? vtx.model(*vtxBodyPart, m) : nullptr;
            if (!model || !vtxModel) return (*error = "model " + std::to_string(b) + "/" + std::to_string(m) + " does not fit", false);
            const int64_t modelBase = model->vertexIndex / kVvdVertexBytes;
            for (int k = 0; k < model->numMeshes; ++k, ++meshId) {
                const MdlMesh* mesh = mdl.mesh(*model, k);
                if (!mesh) return (*error = "mesh " + std::to_string(meshId) + " does not fit", false);
                TriangleMesh& built = out->meshes.emplace_back();
                built.textureSlot = mesh->material;
                built.vertices.resize(static_cast<size_t>(std::max(mesh->numVertices, 0)));
                for (size_t i = 0; i < built.vertices.size(); ++i) {
                    const int64_t raw = source.rawIndex(modelBase + mesh->vertexOffset + static_cast<int64_t>(i));
                    if (raw < 0) return (*error = "mesh " + std::to_string(meshId) + ": vertex " + std::to_string(i) + " is outside the .vvd", false);
                    const VvdVertex& file = source.vertex(raw);
                    TrianglesVertex& vertex = built.vertices[i];
                    std::memset(&vertex, 0, sizeof vertex);
                    vertex.position = file.position;
                    vertex.normal = file.normal;
                    if (source.hasTangents()) {
                        const Vec4 tangent = source.tangent(raw);
                        std::memcpy(vertex.tangent, &tangent, sizeof vertex.tangent);
                    }
                    vertex.texCoord[0] = file.u;
                    vertex.texCoord[1] = file.v;
                    vertex.numBones = file.numBones;
                    for (int w = 0; w < std::min<int>(file.numBones, kMaxBonesPerVertex); ++w) {
                        vertex.boneWeight[w] = file.weight[w];
                        vertex.boneIndex[w] = static_cast<uint8_t>(file.bone[w]);
                    }
                }

                built.lodIndices.resize(static_cast<size_t>(numLods));
                for (int lod = 0; lod < numLods; ++lod) {
                    const VtxModelLod* vtxLod = vtx.lod(*vtxModel, lod);
                    const VtxMesh* vtxMesh = vtxLod ? vtx.mesh(*vtxLod, k) : nullptr;
                    if (!vtxMesh) return (*error = "LOD " + std::to_string(lod) + ": mesh " + std::to_string(meshId) + " is missing from the .vtx", false);
                    std::vector<uint16_t> groupTriangles;
                    for (int g = 0; g < vtxMesh->numStripGroups; ++g) {
                        const VtxStripGroup* group = vtx.stripGroup(*vtxMesh, g);
                        const VtxVertex* groupVertices = group ? vtx.vertices(*group) : nullptr;
                        const VtxIndex* indices = group ? vtx.indices(*group) : nullptr;
                        if (!group || (group->numVerts && !groupVertices) || (group->numIndices && !indices)) return (*error = "a strip group does not fit", false);
                        groupTriangles.clear();
                        for (int s = 0; s < group->numStrips; ++s) {
                            const VtxStrip* strip = vtx.strip(*group, s);
                            if (!strip || strip->numIndices < 0 || strip->indexOffset < 0 || int64_t{strip->indexOffset} + strip->numIndices > group->numIndices)
                                return (*error = "a strip's indices do not fit its group", false);
                            appendDecalStripTriangles((strip->flags & kStripTriStrip) != 0, indices + strip->indexOffset, strip->numIndices, &groupTriangles);
                        }
                        for (const uint16_t index : groupTriangles) {
                            if (index >= group->numVerts) return (*error = "an index lies outside its strip group", false);
                            built.lodIndices[static_cast<size_t>(lod)].push_back(groupVertices[index].origMeshVertId);
                        }
                    }
                }
            }
        }
    }
    return true;
}

void releaseTriangles(GetTrianglesOutput* out, const EngineAllocator& memory) { clearBatches(&out->batches, memory); }

bool getTriangles(const MdlView& mdl, const HardwareModel& model, const TriangleGeometry& geometry, const TrianglesQuery& query,
                  const BoneMatrix* boneToWorld, const EngineAllocator& memory, GetTrianglesOutput* out) {
    clearBatches(&out->batches, memory);
    if (query.numLods <= 0) return true;
    const int lod = trianglesLod(query);
    computePoseToWorld(mdl, kBoneUsedByVertexLod0 << lod, boneToWorld, out->poseToWorld);

    for (size_t part = 0; part < model.body.bodyParts.size(); ++part) {
        const ModelSpan* span = model.body.selectModel(part, query.body);
        if (!span) continue;
        for (uint32_t k = 0; k < span->numMeshes; ++k) {
            const uint32_t meshId = span->firstMesh + k;
            if (meshId >= geometry.meshes.size()) return true;
            const TriangleMesh& mesh = geometry.meshes[meshId];

            if (!growVector(&out->batches, 1, sizeof(TrianglesBatch), memory)) return false;
            TrianglesBatch& batch = static_cast<TrianglesBatch*>(out->batches.memory)[out->batches.size - 1];
            std::memset(&batch, 0, sizeof batch);

            if (!mesh.vertices.empty()) {
                if (!growVector(&batch.vertices, static_cast<int>(mesh.vertices.size()), sizeof(TrianglesVertex), memory)) return false;
                std::memcpy(batch.vertices.memory, mesh.vertices.data(), mesh.vertices.size() * sizeof(TrianglesVertex));
            }
            const size_t texture = static_cast<size_t>(model.body.textureOf(query.skin, mesh.textureSlot));
            batch.material = texture < model.materials.size() ? model.materials[texture] : nullptr;

            const std::vector<int32_t> noIndices;
            const std::vector<int32_t>& indices = static_cast<size_t>(lod) < mesh.lodIndices.size() ? mesh.lodIndices[static_cast<size_t>(lod)] : noIndices;
            if (!indices.empty()) {
                // Stock adds the indices one at a time: the first one allocates a cache line's worth and the rest double it.
                if (!growVector(&batch.indices, 1, sizeof(int32_t), memory) || !growVector(&batch.indices, static_cast<int>(indices.size()) - 1, sizeof(int32_t), memory)) return false;
                std::memcpy(batch.indices.memory, indices.data(), indices.size() * sizeof(int32_t));
            }
        }
    }
    return true;
}

}   // namespace sr
