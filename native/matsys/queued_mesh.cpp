#include "queued_mesh.h"

#include <algorithm>
#include <cstring>
#include <new>

#include "../render/software_occluders.h"
#include "queued_context.h"
#include "sa12/vertexdesc.h"

namespace g64ms {

namespace {

uint16_t* scratchIndices() {
    static uint16_t scratch[8];
    return scratch;
}

// A block and its vertices are one allocation.
KeptVertices* MakeKeptVertices(const KeptVertex* vertices, int count) {
    if (!vertices || count <= 0) return nullptr;
    const size_t bytes = static_cast<size_t>(count) * sizeof(KeptVertex);
    auto* block = static_cast<KeptVertices*>(::operator new(sizeof(KeptVertices) + bytes));
    auto* copy = reinterpret_cast<KeptVertex*>(block + 1);
    std::memcpy(copy, vertices, bytes);
    return new (block) KeptVertices{1, count, copy};
}

bool TakeKeptVertices(KeptVertices* block, void* destination) { return QueuedMesh::takeKept(*block, destination); }

}   // namespace

void ReleaseKeptVertices(KeptVertices* block) {
    if (--block->users == 0) ::operator delete(block);
}

const KeptVerticesApi& KeptVerticesOfMeshes() {
    static constexpr KeptVerticesApi api{&MakeKeptVertices, &ReleaseKeptVertices, &TakeKeptVertices};
    return api;
}

QueuedMesh::QueuedMesh(QueuedRenderContext& owner, VertexFormat_t format, bool dynamic)
    : owner_(owner), dynamic_(dynamic), batchVertices_(owner.batchPages_), batchIndices_(owner.batchPages_) {
    setFormat(format);
}

QueuedMesh::~QueuedMesh() {
    forgetKept(0);
    if (writing_ == this) writing_ = nullptr;
}

void QueuedMesh::setFormat(VertexFormat_t format) {
    ++dataVersion_;
    format_ = format;
    stride_ = 0;
    if (format) {
        VertexDesc_t desc;
        sa12::ComputeVertexDesc(nullptr, format, desc);
        stride_ = desc.m_ActualVertexSize;
    }
}

void QueuedMesh::BeginCastBuffer(VertexFormat_t format) {
    writeKept();
    if (dynamic_) batchVertices_.detach();   // vertices of another size can start inside the ones already drawn
    setFormat(format);
}

uint8_t* QueuedMesh::reserveVertices(size_t bytes) {
    if (dynamic_) return reinterpret_cast<uint8_t*>(batchVertices_.reserve(bytes));
    if (vertices_.size() < bytes) vertices_.resize(bytes);
    return vertices_.data();
}

uint16_t* QueuedMesh::reserveIndices(size_t count) {
    if (dynamic_) return reinterpret_cast<uint16_t*>(batchIndices_.reserve(count * sizeof(uint16_t)));
    if (indices_.size() < count) indices_.resize(count);
    return indices_.data();
}

int QueuedMesh::maxVertices() const {
    return stride_ ? (std::min)(static_cast<int>(DYNAMIC_VERTEX_BUFFER_MEMORY / stride_), 65535) : 0;
}

int QueuedMesh::GetRoomRemaining() const { return dynamic_ ? maxVertices() - vertexCount_ : 0; }

void QueuedMesh::startVertices() {
    forgetKept(0);
    batchVertices_.startNext();
}

void QueuedMesh::newBatch() {
    ++dataVersion_;
    startVertices();
    batchIndices_.startNext();
    vertexCount_ = 0;
    indexCount_ = 0;
    drawn_ = false;
}

void QueuedMesh::beginDynamic(VertexFormat_t requested, int boneWeights, VertexFormat_t layout, IMesh* vertexOverride, IMesh* indexOverride) {
    ++dataVersion_;
    requestedFormat_ = requested;
    requestedBoneWeights_ = boneWeights;
    vertexOverride_ = vertexOverride;
    const bool ownIndices = indexOverride == this;
    indexOverride_ = ownIndices ? nullptr : indexOverride;
    setFormat(vertexOverride ? vertexOverride->GetVertexFormat() : layout);
    if (ownIndices) {
        // The shader API's mesh keeps its indices when it is its own index override (a batch over indices the game wrote into it).
        startVertices();
        vertexCount_ = 0;
        drawn_ = false;
    } else {
        newBatch();
    }
}

std::shared_ptr<const occlusion::software::MeshPositions> QueuedMesh::positions() {
    if (positions_ && positionsVersion_ == dataVersion_) return positions_;
    positions_.reset();
    const size_t bytes = static_cast<size_t>(vertexCount_) * stride_;
    if (bytes == 0 || bytes > vertices_.size() || lockedVertices_) return nullptr;
    VertexDesc_t desc;
    sa12::ComputeVertexDesc(vertices_.data(), format_, desc);
    if (desc.m_VertexSize_Position == 0) return nullptr;
    auto copy = std::make_shared<occlusion::software::MeshPositions>();
    copy->points.resize(static_cast<size_t>(vertexCount_));
    const auto* source = reinterpret_cast<const uint8_t*>(desc.m_pPosition);
    for (std::array<float, 3>& point : copy->points) {
        std::memcpy(point.data(), source, sizeof point);
        source += stride_;
    }
    positions_ = std::move(copy);
    positionsVersion_ = dataVersion_;
    return positions_;
}

// ---- vertices

bool QueuedMesh::Lock(int vertexCount, bool append, VertexDesc_t& desc) {
    ++dataVersion_;
    if (vertexCount <= 0 || !stride_) {
        sa12::ComputeVertexDesc(nullptr, 0, desc);
        desc.m_nFirstVertex = 0;
        desc.m_nOffset = 0;
        return false;
    }
    if (dynamic_ && vertexCount_ + vertexCount > maxVertices()) {
        startVertices();
        batchIndices_.startNext();
        vertexCount_ = 0;
        indexCount_ = 0;
    }
    const int first = dynamic_ || append ? vertexCount_ : 0;
    forgetKept(first);   // of a lock that was given up
    uint8_t* vertices = reserveVertices(static_cast<size_t>(first + vertexCount) * stride_);
    sa12::ComputeVertexDesc(vertices + static_cast<size_t>(first) * stride_, format_, desc);
    desc.m_nFirstVertex = first;
    desc.m_nOffset = static_cast<uint32_t>(first * stride_);
    lockFirstVertex_ = first;
    lockVertexCount_ = vertexCount;
    lockedVertices_ = true;
    return true;
}

void QueuedMesh::Unlock(int vertexCount, VertexDesc_t&) {
    if (!lockedVertices_) return;
    lockedVertices_ = false;
    vertexCount_ = (std::max)(vertexCount_, lockFirstVertex_ + (std::max)(vertexCount, 0));
    if (dynamic_) batchVertices_.written(static_cast<size_t>(vertexCount_) * stride_);
}

// ---- vertices that stay with their owner

bool QueuedMesh::takeKept(KeptVertices& block, const void* destination) {
    QueuedMesh* mesh = writing_;
    if (!mesh || !mesh->lockedVertices_ || mesh->stride_ != kKeptMeshStride || block.count <= 0) return false;
    const auto at = reinterpret_cast<uintptr_t>(destination), base = reinterpret_cast<uintptr_t>(mesh->vertexData());
    const uintptr_t begin = base + static_cast<size_t>(mesh->lockFirstVertex_) * kKeptMeshStride;
    const uintptr_t end = begin + static_cast<size_t>(mesh->lockVertexCount_) * kKeptMeshStride;
    if (at < begin || at >= end || (at - base) % kKeptMeshStride || (end - at) / kKeptMeshStride < static_cast<size_t>(block.count)) return false;
    const int first = static_cast<int>((at - base) / kKeptMeshStride);
    // Spans are written front to back: vertices behind the last one, or the memory is used plainly.
    if (!mesh->kept_.empty() && first < mesh->kept_.back().firstVertex + mesh->kept_.back().block->count) {
        mesh->writeKept();
        return false;
    }
    ++block.users;
    mesh->kept_.push_back({first, &block});
    return true;
}

void QueuedMesh::forgetKept(int firstVertex) {
    for (; !kept_.empty() && kept_.back().firstVertex >= firstVertex; kept_.pop_back()) ReleaseKeptVertices(kept_.back().block);
}

void QueuedMesh::writeKept() {
    uint8_t* vertices = kept_.empty() ? nullptr : reserveVertices(0);
    for (const KeptSpan& span : kept_) WriteKeptVertices(vertices + static_cast<size_t>(span.firstVertex) * kKeptMeshStride, span.block->vertices, span.block->count);
    forgetKept(0);
}

// ---- indices

uint16_t* QueuedMesh::indexLock(int count, int first, IndexDesc_t& desc) {
    ++dataVersion_;
    if (count <= 0) {
        desc.m_pIndices = scratchIndices();
        desc.m_nIndexSize = 0;
        desc.m_nFirstIndex = 0;
        desc.m_nOffset = 0;
        return nullptr;
    }
    desc.m_pIndices = reserveIndices(static_cast<size_t>(first + count)) + first;
    desc.m_nIndexSize = 1;
    desc.m_nFirstIndex = static_cast<uint32_t>(first);
    desc.m_nOffset = static_cast<uint32_t>(first * 2);
    lockFirstIndex_ = first;
    lockedIndices_ = true;
    return desc.m_pIndices;
}

bool QueuedMesh::Lock(int indexCount, bool append, IndexDesc_t& desc) {
    return indexLock(indexCount, dynamic_ || append ? indexCount_ : 0, desc) != nullptr;
}

void QueuedMesh::Unlock(int indexCount, IndexDesc_t&) {
    if (!lockedIndices_) return;
    lockedIndices_ = false;
    indexCount_ = (std::max)(indexCount_, lockFirstIndex_ + (std::max)(indexCount, 0));
    if (dynamic_) batchIndices_.written(static_cast<size_t>(indexCount_) * sizeof(uint16_t));
}

void QueuedMesh::ModifyBegin(bool readOnly, int firstIndex, int indexCount, IndexDesc_t& desc) {
    if (dynamic_ && !readOnly) batchIndices_.detach();
    indexLock(indexCount, firstIndex, desc);
    if (readOnly) lockedIndices_ = false;
}

void QueuedMesh::ModifyEnd(IndexDesc_t& desc) { Unlock(0, desc); }

// ---- the mesh

void QueuedMesh::SetPrimitiveType(MaterialPrimitiveType_t type) {
    primitive_ = type;
    if (!dynamic_) owner_.recordPrimitive(*this, type);
}

void QueuedMesh::Draw(int firstIndex, int indexCount) { owner_.drawMesh(*this, firstIndex, indexCount); }

void QueuedMesh::Draw(CPrimList* lists, int listCount) {
    for (int i = 0; i < listCount; ++i) owner_.drawMesh(*this, lists[i].m_FirstIndex, lists[i].m_NumIndices);
}

void QueuedMesh::SetColorMesh(IMesh* colorMesh, int vertexOffset) { owner_.recordColorMesh(*this, colorMesh, vertexOffset); }
void QueuedMesh::SetFlexMesh(IMesh* mesh, int vertexOffset) { owner_.recordFlexMesh(*this, mesh, vertexOffset); }
void QueuedMesh::DisableFlexMesh() { owner_.recordFlexMesh(*this, nullptr, 0); }

void QueuedMesh::LockMesh(int vertexCount, int indexCount, MeshDesc_t& desc) {
    if (dynamic_ && drawn_) newBatch();
    if (vertexOverride_) vertexCount = 0;
    if (indexOverride_) indexCount = 0;
    Lock(vertexCount, false, static_cast<VertexDesc_t&>(desc));
    if (vertexCount <= 0) desc.m_nFirstVertex = dynamic_ ? vertexCount_ : 0;
    if (primitive_ != MATERIAL_POINTS) {
        indexLock(indexCount, dynamic_ ? indexCount_ : 0, desc);
    } else {
        desc.m_pIndices = scratchIndices();
        desc.m_nIndexSize = 0;
        desc.m_nFirstIndex = 0;
        static_cast<IndexDesc_t&>(desc).m_nOffset = 0;
    }
    if (!dynamic_) lockFirstVertex_ = 0, lockFirstIndex_ = 0;
    if (dynamic_) writing_ = this;   // a static mesh may be written by another thread
}

void QueuedMesh::UnlockMesh(int vertexCount, int indexCount, MeshDesc_t& desc) {
    if (dynamic_) writing_ = nullptr;
    const int firstVertex = lockFirstVertex_;
    const int firstIndex = lockFirstIndex_;
    // As a Direct3D 9 buffer, a static mesh keeps all that was written in the lock: the engine unlocks a prop's baked vertex colours with
    // 0 vertices (engine.dll 0x10CCF8).
    if (!dynamic_ && lockedVertices_ && vertexCount == 0) vertexCount = lockVertexCount_;
    Unlock(vertexCount, static_cast<VertexDesc_t&>(desc));
    if (primitive_ != MATERIAL_POINTS) Unlock(indexCount, static_cast<IndexDesc_t&>(desc));
    if (!dynamic_) uploadStatic(firstVertex, vertexCount, firstIndex, indexCount, false);
}

void QueuedMesh::ModifyBegin(int firstVertex, int vertexCount, int firstIndex, int indexCount, MeshDesc_t& desc) {
    ModifyBeginEx(false, firstVertex, vertexCount, firstIndex, indexCount, desc);
}

void QueuedMesh::ModifyBeginEx(bool readOnly, int firstVertex, int vertexCount, int firstIndex, int indexCount, MeshDesc_t& desc) {
    ++dataVersion_;
    writeKept();
    if (dynamic_ && !readOnly) {
        batchVertices_.detach();
        batchIndices_.detach();
    }
    const size_t vertexRoom = dynamic_ ? batchVertices_.room() : vertices_.size();
    if (stride_ && vertexCount > 0 && static_cast<size_t>(firstVertex + vertexCount) * stride_ <= vertexRoom) {
        sa12::ComputeVertexDesc(reserveVertices(0) + static_cast<size_t>(firstVertex) * stride_, format_, desc);
        lockFirstVertex_ = firstVertex;
        lockedVertices_ = !readOnly;
    } else {
        sa12::ComputeVertexDesc(nullptr, 0, desc);
    }
    desc.m_nFirstVertex = firstVertex;
    static_cast<VertexDesc_t&>(desc).m_nOffset = static_cast<uint32_t>(firstVertex * stride_);
    indexLock(indexCount, firstIndex, desc);
    if (readOnly) lockedIndices_ = false;
    pendingModify_ = {firstVertex, vertexCount, firstIndex, indexCount, !readOnly};
}

void QueuedMesh::ModifyEnd(MeshDesc_t&) {
    lockedVertices_ = lockedIndices_ = false;
    if (!pendingModify_.write || dynamic_) return;
    uploadStatic(pendingModify_.firstVertex, pendingModify_.vertexCount, pendingModify_.firstIndex, pendingModify_.indexCount, true);
    pendingModify_.write = false;
}

void QueuedMesh::uploadStatic(int firstVertex, int vertexCount, int firstIndex, int indexCount, bool modify) {
    if (vertexCount < 0) vertexCount = 0;
    if (indexCount < 0) indexCount = 0;
    const size_t vertexEnd = static_cast<size_t>(firstVertex + vertexCount) * stride_;
    const size_t indexEnd = static_cast<size_t>(firstIndex + indexCount);
    if (vertexEnd > vertices_.size() || indexEnd > indices_.size()) return;
    owner_.recordUpload(*this, firstVertex, vertexCount, firstIndex, indexCount, modify);
}

}   // namespace g64ms
