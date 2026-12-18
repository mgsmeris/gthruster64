// IStudioRender::GetTriangles (slot 43, stock 0x180027200): the model's triangles, per mesh, into the caller's own containers.
//
// The caller passes a GetTriangles_Output_t, two nested CUtlVectors it owns and frees with tier0's allocator, so the batches and their
// vertex and index vectors are grown here with the same allocator and the same growth rules as stock (the CUtlMemory rules read from
// 0x180027A80, 0x180027B90 and 0x180027CF0). The geometry comes from the .vvd and .vtx the way stock reads it: a mesh's vertices are
// its run of the model's vertex array and the indices are the .vtx's, mapped through each strip group's vertex table to mesh-local
// vertex ids, strips and lists in the order decal_triangles.h describes.
#pragma once
#include "a2_api.h"
#include "mdl_view.h"
#include "model_finish.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sr {

// GetTriangles_Vertex_t.
struct TrianglesVertex {
    Vec3 position;
    Vec3 normal;
    float tangent[4];
    float texCoord[2];
    float boneWeight[4];
    int32_t boneIndex[4];
    int32_t numBones;
};
static_assert(sizeof(TrianglesVertex) == 0x54, "GetTriangles_Vertex_t as stock indexes it (imul 0x54)");

// CUtlVector<T> on x64: CUtlMemory (pointer, allocation count, grow size), the size, and the debugger's element pointer.
struct UtlVectorLayout {
    void* memory;
    int32_t allocationCount;
    int32_t growSize;
    int32_t size;
    int32_t padding;
    void* elements;
};
static_assert(sizeof(UtlVectorLayout) == 0x20, "CUtlVector on x64");

// GetTriangles_MaterialBatch_t.
struct TrianglesBatch {
    void* material;
    UtlVectorLayout vertices;       // of TrianglesVertex
    UtlVectorLayout indices;        // of int32_t, three per triangle: mesh-local vertex ids
};
static_assert(sizeof(TrianglesBatch) == 0x48 && offsetof(TrianglesBatch, indices) == 0x28, "GetTriangles_MaterialBatch_t as stock indexes it (stride 0x48)");

constexpr int kMaxStudioBones = 256;   // stock's bone loops stop at 0x100

// GetTriangles_Output_t.
struct GetTrianglesOutput {
    UtlVectorLayout batches;        // of TrianglesBatch
    BoneMatrix poseToWorld[kMaxStudioBones];
};
static_assert(offsetof(GetTrianglesOutput, poseToWorld) == 0x20, "the bone matrices follow the batch vector (0x180027200 passes out + 0x20)");

// tier0's g_pMemAlloc, which owns every block the caller's vectors hold. Alloc, Realloc and Free are the slots stock calls (1, 3 and 5).
class EngineAllocator {
public:
    // Finds g_pMemAlloc in the loaded tier0.dll; false when tier0 is not loaded.
    bool attach();
    void* alloc(size_t bytes) const;
    void* realloc(void* block, size_t bytes) const;
    void free(void* block) const;

private:
    void* object_ = nullptr;
    void** vtable_ = nullptr;
};

// One mesh as GetTriangles hands it out.
struct TriangleMesh {
    int32_t textureSlot = 0;                        // mstudiomesh_t::material, a skin-ref slot
    std::vector<TrianglesVertex> vertices;          // the mesh's own vertices, whatever the LOD
    std::vector<std::vector<int32_t>> lodIndices;   // per LOD, the triangle list in mesh-local vertex ids
};

struct TriangleGeometry {
    std::vector<TriangleMesh> meshes;               // by mesh id
};

// Reads every mesh of the model from its files. Fails with a reason when a vertex or index lies outside them.
bool buildTriangleGeometry(const MdlView& mdl, const VvdView& vvd, const VtxView& vtx, TriangleGeometry* out, std::string* error);

// What DrawModelInfo and the hardware data say about the call.
struct TrianglesQuery {
    int rootLod = 0, numLods = 0;
    int lod = 0;                                    // DrawModelInfo::m_Lod: -2 is the last LOD, below 0 the first
    int body = 0, skin = 0;
};

// Stock's LOD choice for the call (0x180027200).
int trianglesLod(const TrianglesQuery& query);

// Releases what `*out` holds, as the start of a call does (CUtlVector::RemoveAll of the batches: their vectors go back to the allocator,
// the batch vector keeps its memory).
void releaseTriangles(GetTrianglesOutput* out, const EngineAllocator& memory);

// Fills `*out` for `model`; `boneToWorld` is the caller's bone to world array. Everything `*out` held is released first. Returns false
// when the caller's vectors could not be grown (they then hold what was built).
bool getTriangles(const MdlView& mdl, const HardwareModel& model, const TriangleGeometry& geometry, const TrianglesQuery& query,
                  const BoneMatrix* boneToWorld, const EngineAllocator& memory, GetTrianglesOutput* out);

}   // namespace sr
