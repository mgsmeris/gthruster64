// The memory a dynamic mesh hands the game to write into, read by the render thread where the game wrote it.
//
// A batch lies in a page; the next batch starts behind it, so what a recorded draw points to is never written again. A frame
// buffer that points into a page keeps the page until the render thread has executed the buffer (FrameBuffer::retain), and a page
// nothing uses any more takes new batches. Everything here belongs to the game thread; the render thread only reads the bytes of
// recorded draws.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "frame_buffer.h"

namespace g64ms {

struct BatchPage {
    explicit BatchPage(size_t bytes) : memory(std::make_unique_for_overwrite<std::byte[]>(bytes)), capacity(bytes) {}
    std::unique_ptr<std::byte[]> memory;
    size_t capacity;
    int users = 0;                 // the batch memory writing into it, and every frame buffer that points into it
    uint64_t keptSerial = ~0ull;   // the last recording buffer that keeps it
};

class BatchPagePool {
public:
    // Over twice the largest batch of vertices (DYNAMIC_VERTEX_BUFFER_MEMORY), so moving a growing batch to a new page stays rare.
    static constexpr size_t kPageBytes = 4 * 1024 * 1024;
    // Unused pages beyond these are freed: a steady frame allocates nothing, a peak does not stay in memory.
    static constexpr size_t kUnusedPagesKept = 8;

    BatchPagePool() = default;
    BatchPagePool(const BatchPagePool&) = delete;
    BatchPagePool& operator=(const BatchPagePool&) = delete;

    BatchPage& acquire(size_t bytes) {
        const auto fits = [bytes](const std::unique_ptr<BatchPage>& page) { return page->users == 0 && page->capacity >= bytes; };
        auto found = std::find_if(pages_.begin(), pages_.end(), fits);
        if (found == pages_.end()) found = pages_.insert(pages_.end(), std::make_unique<BatchPage>((std::max)(bytes, kPageBytes)));
        BatchPage& page = **found;
        ++page.users;
        size_t unused = 0;
        std::erase_if(pages_, [&unused](const std::unique_ptr<BatchPage>& entry) { return entry->users == 0 && ++unused > kUnusedPagesKept; });
        return page;
    }
    size_t pageCount() const { return pages_.size(); }

private:
    std::vector<std::unique_ptr<BatchPage>> pages_;
};

// The vertices or the indices of one dynamic mesh: the current batch and the page it lies in.
class BatchMemory {
public:
    explicit BatchMemory(BatchPagePool& pool) : pool_(pool) {}
    ~BatchMemory() { leavePage(); }
    BatchMemory(const BatchMemory&) = delete;
    BatchMemory& operator=(const BatchMemory&) = delete;

    std::byte* data() const { return page_ ? page_->memory.get() + start_ : nullptr; }
    // Bytes from the batch's start to the end of its page.
    size_t room() const { return page_ ? page_->capacity - start_ : 0; }

    // Room for a batch of `bytes`; what was written of it so far moves along when it needs another page.
    std::byte* reserve(size_t bytes) {
        if (room() < bytes) move(bytes);
        return data();
    }
    // The batch's first `bytes` are written.
    void written(size_t bytes) { used_ = (std::max)(used_, bytes); }

    // The next batch starts behind what was written.
    void startNext() {
        if (used_ == 0) return;
        start_ = (std::min)(start_ + alignUp(used_), page_->capacity);
        used_ = 0;
    }

    // Before written bytes change: recorded draws keep the old ones, the batch goes on in a copy.
    void detach() {
        if (used_ == 0) return;
        const std::byte* old = data();
        const size_t bytes = used_;
        startNext();
        if (room() < bytes) {
            BatchPage& next = pool_.acquire(bytes);   // the old page is still ours, so it is not the one handed out
            std::memcpy(next.memory.get(), old, bytes);
            enterPage(next);
        } else {
            std::memcpy(data(), old, bytes);
        }
        used_ = bytes;
    }

    // Keeps the page for the recording buffer `serial`, which points into it.
    void keepFor(FrameBuffer& buffer, uint64_t serial) {
        if (!page_ || page_->keptSerial == serial) return;
        page_->keptSerial = serial;
        ++page_->users;
        buffer.retain(page_, [](void* page) { --static_cast<BatchPage*>(page)->users; });
    }

private:
    // Vertices are written with aligned SSE stores.
    static size_t alignUp(size_t bytes) { return (bytes + FrameBuffer::kAlignment - 1) & ~(FrameBuffer::kAlignment - 1); }

    void leavePage() {
        if (page_) --page_->users;
    }
    void enterPage(BatchPage& page) {
        leavePage();
        page_ = &page;
        start_ = 0;
    }
    void move(size_t bytes) {
        BatchPage& next = pool_.acquire(bytes);
        if (used_) std::memcpy(next.memory.get(), data(), used_);
        enterPage(next);
    }

    BatchPagePool& pool_;
    BatchPage* page_ = nullptr;
    size_t start_ = 0;   // of the batch, in the page
    size_t used_ = 0;    // of the batch, from its start
};

}   // namespace g64ms
