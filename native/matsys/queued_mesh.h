// QueuedMesh: the mesh object the game thread holds while the render thread is on (queued_context.h). The game fills
// and draws it exactly as it would the shader API's mesh; the mesh keeps the data on the game side and has the context
// record what the render thread needs to rebuild the same mesh and draw it there.
//
// A dynamic mesh is one object per context. The game writes its vertices and indices into memory the recorded draws point to
// (batch_memory.h); the render thread writes them into the shader API's dynamic mesh and draws.
// A static mesh has a twin created on the render thread (`backing`, which only the render thread reads or writes); the
// game thread's copy answers the queries and keeps the data the game wrote, and every change is recorded.
#pragma once
#include <cstdint>
#include <memory>
#include <vector>

#include "materialsystem/imesh.h"

#include "batch_memory.h"
#include "gmod/imatrendercontext.h"
#include "kept_vertices.h"

namespace occlusion::software {
struct MeshPositions;
}

namespace g64ms {

class QueuedRenderContext;

// The functions G64RenderKeptVertices hands out, for the meshes below.
const KeptVerticesApi& KeptVerticesOfMeshes();
void ReleaseKeptVertices(KeptVertices* block);

class QueuedMesh final : public IMesh {
public:
    QueuedMesh(QueuedRenderContext& owner, VertexFormat_t format, bool dynamic);
    ~QueuedMesh();

    // ---- what the context does with it
    // The dynamic mesh for the next draw: the format the game asked for (0: the material's own), the bone weights of
    // the context, the format the vertices are laid out in, and the overrides it uses.
    void beginDynamic(VertexFormat_t requested, int boneWeights, VertexFormat_t layout, IMesh* vertexOverride, IMesh* indexOverride);
    VertexFormat_t requestedFormat() const { return requestedFormat_; }
    int requestedBoneWeights() const { return requestedBoneWeights_; }
    // For the context's commands: the render thread's twin, null until it was created there.
    IMesh* backing() const { return backing_; }
    void setBacking(IMesh* backing) { backing_ = backing; }
    VertexFormat_t format() const { return format_; }
    MaterialPrimitiveType_t primitive() const { return primitive_; }
    IMesh* vertexOverride() const { return vertexOverride_; }
    IMesh* indexOverride() const { return indexOverride_; }
    int vertexBytes() const { return stride_; }
    int pendingVertices() const { return vertexCount_; }
    int pendingIndices() const { return indexCount_; }
    const uint8_t* vertexData() const { return dynamic_ ? reinterpret_cast<const uint8_t*>(batchVertices_.data()) : vertices_.data(); }
    const uint16_t* indexData() const { return dynamic_ ? reinterpret_cast<const uint16_t*>(batchIndices_.data()) : indices_.data(); }
    // A dynamic mesh's: the recording buffer `serial` points into its vertices or indices, which stay as they are until it was executed.
    void keepVertices(FrameBuffer& buffer, uint64_t serial) { batchVertices_.keepFor(buffer, serial); }
    void keepIndices(FrameBuffer& buffer, uint64_t serial) { batchIndices_.keepFor(buffer, serial); }
    // The dynamic mesh the game writes now, for vertices that stay with their owner (kept_vertices.h): whether it takes the block for
    // the bytes at `destination`. The batch's vertexData() has no such vertices; whoever reads it asks for keptVertices() too.
    static bool takeKept(KeptVertices& block, const void* destination);
    const std::vector<KeptSpan>& keptVertices() const { return kept_; }
    // Writes them into the batch after all, for a reader or writer that needs the plain bytes.
    void writeKept();
    // A copy of a static mesh's vertex positions, made when first asked for and again after the mesh was written (the occluders of
    // software_occlusion.h, whose workers read it while the game goes on). Null for a mesh without positions.
    std::shared_ptr<const occlusion::software::MeshPositions> positions();
    // Whether positions() has that copy already.
    bool hasPositions() const { return positions_ && positionsVersion_ == dataVersion_; }
    // The data was sent: a dynamic mesh may start a new batch.
    void drawn() { drawn_ = true; }
    bool isDrawn() const { return drawn_; }
    // Moves on every lock, format and batch change: data sent with the same version is the same data.
    uint32_t dataVersion() const { return dataVersion_; }
    // The context's: the recording buffer and the data version this mesh was last drawn whole with. The game draws one filled mesh
    // in many index ranges (the world's surfaces by material); those draws reuse what the render thread uploaded for the first.
    struct Sent {
        uint64_t serial = ~0ull;
        uint32_t version = 0;
    } sent;

    // ---- IVertexBuffer
    int VertexCount() const override { return vertexCount_; }
    VertexFormat_t GetVertexFormat() const override { return format_; }
    bool IsDynamic() const override { return dynamic_; }
    void BeginCastBuffer(VertexFormat_t format) override;
    void BeginCastBuffer(MaterialIndexFormat_t) override {}
    void EndCastBuffer() override {}
    int GetRoomRemaining() const override;
    bool Lock(int vertexCount, bool append, VertexDesc_t& desc) override;
    void Unlock(int vertexCount, VertexDesc_t& desc) override;
    void Spew(int, const VertexDesc_t&) override {}
    void ValidateData(int, const VertexDesc_t&) override {}

    // ---- IIndexBuffer
    int IndexCount() const override { return indexCount_; }
    MaterialIndexFormat_t IndexFormat() const override { return MATERIAL_INDEX_FORMAT_16BIT; }
    bool Lock(int indexCount, bool append, IndexDesc_t& desc) override;
    void Unlock(int indexCount, IndexDesc_t& desc) override;
    void ModifyBegin(bool readOnly, int firstIndex, int indexCount, IndexDesc_t& desc) override;
    void ModifyEnd(IndexDesc_t& desc) override;
    void Spew(int, const IndexDesc_t&) override {}
    void ValidateData(int, const IndexDesc_t&) override {}

    // ---- IMesh
    void SetPrimitiveType(MaterialPrimitiveType_t type) override;
    void Draw(int firstIndex, int indexCount) override;
    void SetColorMesh(IMesh* colorMesh, int vertexOffset) override;
    void Draw(CPrimList* lists, int listCount) override;
    void CopyToMeshBuilder(int, int, int, int, int, CMeshBuilder&) override {}
    void Spew(int, int, const MeshDesc_t&) override {}
    void ValidateData(int, int, const MeshDesc_t&) override {}
    void LockMesh(int vertexCount, int indexCount, MeshDesc_t& desc) override;
    void ModifyBegin(int firstVertex, int vertexCount, int firstIndex, int indexCount, MeshDesc_t& desc) override;
    void ModifyEnd(MeshDesc_t& desc) override;
    void UnlockMesh(int vertexCount, int indexCount, MeshDesc_t& desc) override;
    void ModifyBeginEx(bool readOnly, int firstVertex, int vertexCount, int firstIndex, int indexCount, MeshDesc_t& desc) override;
    void SetFlexMesh(IMesh* mesh, int vertexOffset) override;
    void DisableFlexMesh() override;
    void MarkAsDrawn() override { drawn_ = true; }
    unsigned ComputeMemoryUsed() override { return static_cast<unsigned>(vertices_.size() + indices_.size() * sizeof(uint16_t)); }

private:
    void setFormat(VertexFormat_t format);
    int maxVertices() const;
    void newBatch();
    // The next vertices are a new batch's.
    void startVertices();
    // The batch no longer refers to kept vertices from `firstVertex` on.
    void forgetKept(int firstVertex);
    // Sends the part of a static mesh written since the lock to the render thread.
    void uploadStatic(int firstVertex, int vertexCount, int firstIndex, int indexCount, bool modify);
    uint16_t* indexLock(int count, int first, IndexDesc_t& desc);
    // The mesh's memory with room for this much from its start; what was written stays.
    uint8_t* reserveVertices(size_t bytes);
    uint16_t* reserveIndices(size_t count);

    QueuedRenderContext& owner_;
    const bool dynamic_;
    VertexFormat_t format_ = 0;
    VertexFormat_t requestedFormat_ = 0;
    int requestedBoneWeights_ = 0;
    int stride_ = 0;
    MaterialPrimitiveType_t primitive_ = MATERIAL_TRIANGLES;
    std::vector<uint8_t> vertices_;     // a static mesh's data
    std::vector<uint16_t> indices_;
    BatchMemory batchVertices_;         // a dynamic mesh's data
    BatchMemory batchIndices_;
    int vertexCount_ = 0, indexCount_ = 0;
    int lockFirstVertex_ = 0, lockFirstIndex_ = 0;
    int lockVertexCount_ = 0;
    static inline QueuedMesh* writing_ = nullptr;   // the dynamic mesh between LockMesh and UnlockMesh; the game thread's
    std::vector<KeptSpan> kept_;                    // in ascending order
    bool lockedVertices_ = false, lockedIndices_ = false;
    bool drawn_ = true;
    uint32_t dataVersion_ = 0;
    std::shared_ptr<const occlusion::software::MeshPositions> positions_;
    uint32_t positionsVersion_ = 0;     // the data version positions_ was copied at
    IMesh* vertexOverride_ = nullptr;
    IMesh* indexOverride_ = nullptr;
    struct Modify {
        int firstVertex = 0, vertexCount = 0, firstIndex = 0, indexCount = 0;
        bool write = false;
    } pendingModify_;
    IMesh* backing_ = nullptr;   // render thread only
};

}   // namespace g64ms
