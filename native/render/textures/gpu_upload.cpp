#include "gpu_upload.h"

#include <algorithm>
#include <chrono>
#include <thread>

namespace g64tex {
namespace {

constexpr uint64_t alignUp(uint64_t value, uint64_t alignment) { return (value + alignment - 1) / alignment * alignment; }

// A band is at most this share of the ring, so that several workers can hold bands at once.
constexpr uint64_t kRingShareForBand = 4;

}   // namespace

GpuUploader::~GpuUploader() {
    if (fence_) waitIdle();
    if (ring_) ring_->Unmap(0, nullptr);
}

bool GpuUploader::create(ID3D12Device* device, uint64_t ringBytes) {
    device_ = device;
    ringBytes_ = alignUp(ringBytes, kPlacementAlignment);

    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue_)))) return false;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) return false;

    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = ringBytes_;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               IID_PPV_ARGS(&ring_))))
        return false;
    void* mapped = nullptr;
    const D3D12_RANGE noRead = {0, 0};
    if (FAILED(ring_->Map(0, &noRead, &mapped))) return false;
    ringMemory_ = static_cast<uint8_t*>(mapped);
    return true;
}

void GpuUploader::reclaimLocked() {
    const uint64_t completed = fence_->GetCompletedValue();
    while (!inFlight_.empty() && inFlight_.front().fence <= completed) {
        Batch batch = std::move(inFlight_.front());
        inFlight_.pop_front();
        tail_ = std::max(tail_, batch.ringEnd);
        batch.resources.clear();
        idle_.push_back(std::move(batch));
    }
}

bool GpuUploader::reserve(uint64_t bytes, Reservation& out) {
    bytes = alignUp(bytes, kPlacementAlignment);
    if (bytes > ringBytes_ / 2) return false;
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        reclaimLocked();
        uint64_t start = head_;
        const uint64_t untilEnd = ringBytes_ - start % ringBytes_;
        if (untilEnd < bytes) start += untilEnd;   // a reservation never wraps; the gap is skipped
        if (start + bytes - tail_ <= ringBytes_) {
            head_ = start + bytes;
            openReservations_.insert(start);
            out.virtualStart = start;
            out.offset = start % ringBytes_;
            out.cpu = ringMemory_ + out.offset;
            out.bytes = bytes;
            return true;
        }
        if (fence_->GetCompletedValue() == UINT64_MAX) return false;   // device removed
        if (inFlight_.empty() && !pending_.empty()) flushLocked();
        if (!inFlight_.empty()) {
            const uint64_t oldest = inFlight_.front().fence;
            lock.unlock();
            waitFor(oldest);
            lock.lock();
        } else if (pending_.empty()) {
            copyQueued_.wait(lock);   // the ring belongs to reservations other threads still write to
        } else {
            copyQueued_.wait_for(lock, std::chrono::milliseconds(1));   // the submission failed: tried again until the device is gone
        }
    }
}

void GpuUploader::queueCopy(PendingCopy copy) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        openReservations_.erase(copy.reservationStart);
        pending_.push_back(std::move(copy));
    }
    copyQueued_.notify_all();
}

uint64_t GpuUploader::flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    return flushLocked();
}

uint64_t GpuUploader::flushLocked() {
    reclaimLocked();
    if (pending_.empty()) return lastSubmitted_.load(std::memory_order_relaxed);

    Batch batch;
    if (!idle_.empty()) {
        batch = std::move(idle_.back());
        idle_.pop_back();
        batch.allocator->Reset();
        batch.list->Reset(batch.allocator.Get(), nullptr);
    } else {
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&batch.allocator))) ||
            FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, batch.allocator.Get(), nullptr,
                                              IID_PPV_ARGS(&batch.list))))
            return lastSubmitted_.load(std::memory_order_relaxed);
    }
    for (PendingCopy& copy : pending_) {
        D3D12_TEXTURE_COPY_LOCATION destination = {};
        destination.pResource = copy.destination.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = copy.subresource;
        D3D12_TEXTURE_COPY_LOCATION source = {};
        source.pResource = ring_.Get();
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint = copy.source;
        batch.list->CopyTextureRegion(&destination, copy.x, copy.y, copy.z, &source, nullptr);
        batch.resources.push_back(std::move(copy.destination));
    }
    pending_.clear();
    batch.list->Close();

    ID3D12CommandList* lists[] = {batch.list.Get()};
    queue_->ExecuteCommandLists(1, lists);
    batch.fence = ++nextFence_;
    queue_->Signal(fence_.Get(), batch.fence);
    batch.ringEnd = openReservations_.empty() ? head_ : *openReservations_.begin();
    lastSubmitted_.store(batch.fence, std::memory_order_release);
    inFlight_.push_back(std::move(batch));
    copyQueued_.notify_all();
    return nextFence_;
}

void GpuUploader::waitFor(uint64_t value) {
    if (fence_->GetCompletedValue() < value) fence_->SetEventOnCompletion(value, nullptr);   // a removed device completes everything
}

// Asks the fence again and again: a timed wait for its event ends on a tick of the system timer, which can be many times the limit.
bool GpuUploader::waitFor(uint64_t value, std::chrono::steady_clock::duration limit) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!isComplete(value)) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    return true;
}

bool GpuUploader::copyBand(GpuTexture& texture, uint32_t mip, uint32_t slice, ImageFormat sourceFormat, const uint8_t* source,
                           uint32_t startRow, uint32_t rows, uint32_t startSlice, uint32_t slices) {
    const GpuTextureDesc& desc = texture.desc();
    const GpuFormat& plan = desc.format;
    const uint32_t width = MipDimension(desc.width, mip), height = MipDimension(desc.height, mip);
    const uint32_t blockRows = BlocksAcross(plan, height);
    const uint64_t pitch = alignUp(GpuRowBytes(plan, width), kRowPitchAlignment);
    const uint64_t sourceRowBytes = uint64_t{BlocksAcross(plan, width)} * GetFormatInfo(sourceFormat)->bytes;

    Reservation reservation;
    if (!reserve(pitch * rows * slices, reservation)) return false;

    const uint32_t startPixelRow = startRow * plan.blockSize;
    const uint32_t bandPixelRows = std::min(rows * plan.blockSize, height - startPixelRow);
    const uint8_t* bandSource = source + (uint64_t{startSlice} * blockRows + startRow) * sourceRowBytes;
    ConvertToGpu(sourceFormat, plan, bandSource, width, bandPixelRows, slices, reservation.cpu, static_cast<size_t>(pitch),
                 static_cast<size_t>(pitch * rows));

    PendingCopy copy;
    copy.destination = texture.resource();
    copy.subresource = texture.subresource(mip, slice);
    copy.x = 0;
    copy.y = startPixelRow;
    copy.z = startSlice;
    copy.source.Offset = reservation.offset;
    copy.source.Footprint.Format = plan.resource;
    copy.source.Footprint.Width = BlocksAcross(plan, width) * plan.blockSize;
    copy.source.Footprint.Height = rows * plan.blockSize;
    copy.source.Footprint.Depth = slices;
    copy.source.Footprint.RowPitch = static_cast<UINT>(pitch);
    copy.reservationStart = reservation.virtualStart;
    queueCopy(std::move(copy));
    uploadedBytes_.fetch_add(pitch * rows * slices, std::memory_order_relaxed);
    return true;
}

bool GpuUploader::uploadImage(GpuTexture& texture, uint32_t mip, uint32_t slice, ImageFormat sourceFormat, const uint8_t* source) {
    const GpuTextureDesc& desc = texture.desc();
    const GpuFormat& plan = desc.format;
    const uint32_t width = MipDimension(desc.width, mip), height = MipDimension(desc.height, mip);
    const uint32_t depth = MipDimension(desc.depth, mip);
    const uint32_t blockRows = BlocksAcross(plan, height);
    const uint64_t pitch = alignUp(GpuRowBytes(plan, width), kRowPitchAlignment);
    const uint64_t bandLimit = ringBytes_ / kRingShareForBand;

    if (depth > 1) {
        const uint64_t sliceBytes = pitch * blockRows;
        if (sliceBytes > bandLimit) return false;
        const uint32_t perBand = static_cast<uint32_t>(std::max<uint64_t>(1, bandLimit / sliceBytes));
        for (uint32_t z = 0; z < depth; z += perBand)
            if (!copyBand(texture, mip, slice, sourceFormat, source, 0, blockRows, z, std::min(perBand, depth - z))) return false;
        return true;
    }
    if (pitch > bandLimit) return false;
    const uint32_t perBand = static_cast<uint32_t>(std::min<uint64_t>(blockRows, bandLimit / pitch));
    for (uint32_t row = 0; row < blockRows; row += perBand)
        if (!copyBand(texture, mip, slice, sourceFormat, source, row, std::min(perBand, blockRows - row), 0, 1)) return false;
    return true;
}

bool GpuUploader::uploadRegion(GpuTexture& texture, uint32_t mip, uint32_t slice, ImageFormat sourceFormat, const uint8_t* source, uint32_t x,
                               uint32_t y, uint32_t width, uint32_t height) {
    const GpuTextureDesc& desc = texture.desc();
    const GpuFormat& plan = desc.format;
    if (plan.blockSize != 1 || desc.depth > 1) return false;
    const uint64_t pitch = alignUp(GpuRowBytes(plan, width), kRowPitchAlignment);
    const size_t sourcePixelBytes = GetFormatInfo(sourceFormat)->bytes;
    const size_t sourceRowBytes = size_t{MipDimension(desc.width, mip)} * sourcePixelBytes;

    Reservation reservation;
    if (!reserve(pitch * height, reservation)) return false;
    // Row by row: the rows of the rectangle are a whole mip's row apart in the source.
    for (uint32_t row = 0; row < height; row++)
        ConvertToGpu(sourceFormat, plan, source + (size_t{y} + row) * sourceRowBytes + size_t{x} * sourcePixelBytes, width, 1, 1,
                     reservation.cpu + row * pitch, static_cast<size_t>(pitch), static_cast<size_t>(pitch));

    PendingCopy copy;
    copy.destination = texture.resource();
    copy.subresource = texture.subresource(mip, slice);
    copy.x = x;
    copy.y = y;
    copy.z = 0;
    copy.source.Offset = reservation.offset;
    copy.source.Footprint.Format = plan.resource;
    copy.source.Footprint.Width = width;
    copy.source.Footprint.Height = height;
    copy.source.Footprint.Depth = 1;
    copy.source.Footprint.RowPitch = static_cast<UINT>(pitch);
    copy.reservationStart = reservation.virtualStart;
    queueCopy(std::move(copy));
    uploadedBytes_.fetch_add(pitch * height, std::memory_order_relaxed);
    return true;
}

}   // namespace g64tex
