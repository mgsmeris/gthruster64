#include "queued_dynamic_buffers.h"

#include <algorithm>
#include <cstring>

#include "sa12/vertexdesc.h"

namespace g64ms {

// ---- vertices

struct DynamicVertexFront::Upload {
    DynamicVertexFront* front;
    const uint8_t* data;
    int first;
    int count;
};

DynamicVertexFront::DynamicVertexFront(RenderQueue& queue, VertexFormat_t format, int capacityVertices, TwinSource twin)
    : queue_(queue), format_(format), capacity_(capacityVertices), twin_(std::move(twin)) {
    VertexDesc_t desc;
    sa12::ComputeVertexDesc(nullptr, format, desc);
    stride_ = desc.m_ActualVertexSize;
    store_.resize(static_cast<size_t>(capacity_) * stride_);
}

bool DynamicVertexFront::Lock(int vertexCount, bool append, VertexDesc_t& desc) {
    if (vertexCount <= 0 || vertexCount > capacity_ || !stride_) {
        sa12::ComputeVertexDesc(nullptr, 0, desc);
        desc.m_nFirstVertex = 0;
        desc.m_nOffset = 0;
        return false;
    }
    if (!append || cursor_ + vertexCount > capacity_) cursor_ = 0;   // the data went out with each Unlock, so overwriting the store is safe
    lockedFirst_ = cursor_;
    locked_ = true;
    sa12::ComputeVertexDesc(store_.data() + static_cast<size_t>(lockedFirst_) * stride_, format_, desc);
    desc.m_nFirstVertex = lockedFirst_;
    desc.m_nOffset = static_cast<unsigned>(lockedFirst_ * stride_);
    return true;
}

void DynamicVertexFront::Unlock(int vertexCount, VertexDesc_t&) {
    if (!locked_) return;
    locked_ = false;
    vertexCount = std::clamp(vertexCount, 0, capacity_ - lockedFirst_);
    cursor_ = lockedFirst_ + vertexCount;
    if (vertexCount == 0) return;
    FrameBuffer& buffer = queue_.recording();
    const size_t bytes = static_cast<size_t>(vertexCount) * stride_;
    auto* data = static_cast<uint8_t*>(buffer.allocateData(bytes));
    std::memcpy(data, store_.data() + static_cast<size_t>(lockedFirst_) * stride_, bytes);
    *buffer.append<Upload>(&DynamicVertexFront::run) = {this, data, lockedFirst_, vertexCount};
}

void DynamicVertexFront::run(void* executor, const void* payload) {
    const auto* upload = static_cast<const Upload*>(payload);
    DynamicVertexFront& front = *upload->front;
    if (!front.twinBuffer_) front.twinBuffer_ = front.twin_(executor);
    if (!front.twinBuffer_) return;
    VertexDesc_t desc;
    if (!front.twinBuffer_->Lock(upload->count, true, desc)) return;
    std::memcpy(desc.m_pPosition, upload->data, static_cast<size_t>(upload->count) * front.stride_);
    front.twinOffset_ = desc.m_nFirstVertex - upload->first;
    front.twinBuffer_->Unlock(upload->count, desc);
}

DynamicVertexFront::Bind DynamicVertexFront::translate(void* executor, int offsetInBytes, int firstVertex) {
    if (!twinBuffer_) twinBuffer_ = twin_(executor);
    return {twinBuffer_, offsetInBytes + twinOffset_ * stride_, firstVertex + twinOffset_};
}

// ---- indices

struct DynamicIndexFront::Upload {
    DynamicIndexFront* front;
    const uint16_t* data;
    int first;
    int count;
};

DynamicIndexFront::DynamicIndexFront(RenderQueue& queue, int capacityIndices, TwinSource twin)
    : queue_(queue), capacity_(capacityIndices), twin_(std::move(twin)) {
    store_.resize(static_cast<size_t>(capacity_));
}

bool DynamicIndexFront::Lock(int indexCount, bool append, IndexDesc_t& desc) {
    if (indexCount <= 0 || indexCount > capacity_) {
        desc.m_pIndices = store_.data();
        desc.m_nIndexSize = 0;
        desc.m_nFirstIndex = 0;
        desc.m_nOffset = 0;
        return false;
    }
    if (!append || cursor_ + indexCount > capacity_) cursor_ = 0;
    lockedFirst_ = cursor_;
    locked_ = true;
    desc.m_pIndices = store_.data() + lockedFirst_;
    desc.m_nIndexSize = 1;
    desc.m_nFirstIndex = static_cast<unsigned>(lockedFirst_);
    desc.m_nOffset = static_cast<unsigned>(lockedFirst_ * 2);
    return true;
}

void DynamicIndexFront::ModifyBegin(bool, int firstIndex, int indexCount, IndexDesc_t& desc) {
    // A dynamic index buffer is only written by appending; a modify writes into the data already there and is not sent again.
    desc.m_pIndices = store_.data() + std::clamp(firstIndex, 0, capacity_ - 1);
    desc.m_nIndexSize = indexCount > 0 ? 1 : 0;
    desc.m_nFirstIndex = static_cast<unsigned>(firstIndex);
    desc.m_nOffset = static_cast<unsigned>(firstIndex * 2);
}

void DynamicIndexFront::Unlock(int indexCount, IndexDesc_t&) {
    if (!locked_) return;
    locked_ = false;
    indexCount = std::clamp(indexCount, 0, capacity_ - lockedFirst_);
    cursor_ = lockedFirst_ + indexCount;
    if (indexCount == 0) return;
    FrameBuffer& buffer = queue_.recording();
    const size_t bytes = static_cast<size_t>(indexCount) * sizeof(uint16_t);
    auto* data = static_cast<uint16_t*>(buffer.allocateData(bytes));
    std::memcpy(data, store_.data() + lockedFirst_, bytes);
    *buffer.append<Upload>(&DynamicIndexFront::run) = {this, data, lockedFirst_, indexCount};
}

void DynamicIndexFront::run(void* executor, const void* payload) {
    const auto* upload = static_cast<const Upload*>(payload);
    DynamicIndexFront& front = *upload->front;
    if (!front.twinBuffer_) front.twinBuffer_ = front.twin_(executor);
    if (!front.twinBuffer_) return;
    IndexDesc_t desc;
    if (!front.twinBuffer_->Lock(upload->count, true, desc)) return;
    std::memcpy(desc.m_pIndices, upload->data, static_cast<size_t>(upload->count) * sizeof(uint16_t));
    front.twinOffset_ = static_cast<int>(desc.m_nFirstIndex) - upload->first;
    front.twinBuffer_->Unlock(upload->count, desc);
}

DynamicIndexFront::Bind DynamicIndexFront::translate(void* executor, int offsetInBytes) {
    if (!twinBuffer_) twinBuffer_ = twin_(executor);
    return {twinBuffer_, offsetInBytes + twinOffset_ * 2};
}

}   // namespace g64ms
