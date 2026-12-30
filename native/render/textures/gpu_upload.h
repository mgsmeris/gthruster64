// Uploads texture data on a copy queue through one persistently mapped ring of upload memory.
//
// Any thread may upload: a worker converts a mip straight into the ring (no staging copy), the
// copy is queued, and flush() submits everything queued so far as one command list. A mip is
// usable by the graphics queue once the fence value flush() returned has completed; the texture
// code publishes residency only then, so the graphics queue never needs a cross-queue wait.
#pragma once
#include "gpu_texture.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <set>
#include <vector>

namespace g64tex {

class GpuUploader {
public:
    static constexpr uint32_t kRowPitchAlignment = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
    static constexpr uint64_t kPlacementAlignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;

    GpuUploader() = default;
    GpuUploader(const GpuUploader&) = delete;
    GpuUploader& operator=(const GpuUploader&) = delete;
    ~GpuUploader();

    bool create(ID3D12Device* device, uint64_t ringBytes);

    // Converts one image of `source` (mip `mip` of array slice `slice`, exactly as the VTF stores
    // it in `sourceFormat`) into the texture's format and queues its copy. Large images go in
    // bands of rows. False when the ring cannot hold even one row band or the device is gone.
    bool uploadImage(GpuTexture& texture, uint32_t mip, uint32_t slice, ImageFormat sourceFormat, const uint8_t* source);
    // The same for one rectangle of the mip, which lies inside it: `source` is still the whole mip. For a texture without depth
    // in a format stored pixel by pixel; false otherwise, and where the ring cannot hold the rectangle.
    bool uploadRegion(GpuTexture& texture, uint32_t mip, uint32_t slice, ImageFormat sourceFormat, const uint8_t* source, uint32_t x,
                      uint32_t y, uint32_t width, uint32_t height);

    // Submits every queued copy; returns the fence value that completes when they have run.
    uint64_t flush();

    bool isComplete(uint64_t value) const { return fence_->GetCompletedValue() >= value; }
    uint64_t lastSubmitted() const { return lastSubmitted_.load(std::memory_order_acquire); }
    void waitFor(uint64_t value);
    // The same for at most `limit`: the copy queue runs a submission after every one before it, and a thread that draws is
    // better off going on without a small copy than standing behind a ring of streamed mips. True when the copies have run.
    bool waitFor(uint64_t value, std::chrono::steady_clock::duration limit);
    void waitIdle() { waitFor(flush()); }

    uint64_t uploadedBytes() const { return uploadedBytes_.load(std::memory_order_relaxed); }
    uint64_t ringBytes() const { return ringBytes_; }

private:
    struct Reservation {
        uint8_t* cpu = nullptr;
        uint64_t offset = 0;         // in the ring buffer
        uint64_t virtualStart = 0;   // position in the endless sequence of reservations
        uint64_t bytes = 0;
    };
    struct PendingCopy {
        Microsoft::WRL::ComPtr<ID3D12Resource> destination;
        uint32_t subresource;
        uint32_t x, y, z;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT source;
        uint64_t reservationStart;
    };
    struct Batch {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> resources;   // kept alive until the copies ran
        uint64_t fence = 0;
        uint64_t ringEnd = 0;
    };

    // Waits while the ring is full, without holding the lock: the threads whose copies free it need that.
    bool reserve(uint64_t bytes, Reservation& out);
    void queueCopy(PendingCopy copy);
    void reclaimLocked();
    uint64_t flushLocked();
    bool copyBand(GpuTexture& texture, uint32_t mip, uint32_t slice, ImageFormat sourceFormat, const uint8_t* source,
                  uint32_t startRow, uint32_t rows, uint32_t startSlice, uint32_t slices);

    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    Microsoft::WRL::ComPtr<ID3D12Resource> ring_;
    uint8_t* ringMemory_ = nullptr;
    uint64_t ringBytes_ = 0;

    std::mutex mutex_;
    std::condition_variable copyQueued_;    // a reservation closed or a batch was submitted: reserve() may go on
    uint64_t head_ = 0;                  // end of the last reservation
    uint64_t tail_ = 0;                  // everything before it has been copied
    std::set<uint64_t> openReservations_;   // starts of reservations whose copy is not queued yet
    std::vector<PendingCopy> pending_;
    std::deque<Batch> inFlight_;
    std::vector<Batch> idle_;
    uint64_t nextFence_ = 0;
    std::atomic<uint64_t> lastSubmitted_{0};
    std::atomic<uint64_t> uploadedBytes_{0};
};

}   // namespace g64tex
