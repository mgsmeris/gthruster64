#include "frame_buffer.h"

#include <algorithm>
#include <cassert>
#include <new>

namespace g64ms {

namespace {

size_t alignUp(size_t value) { return (value + FrameBuffer::kAlignment - 1) & ~(FrameBuffer::kAlignment - 1); }

// Chunks are allocated with new[], which guarantees the alignment of the largest scalar type only; the arenas hand out
// 16-byte aligned memory by rounding the chunk's start up.
std::byte* alignedStart(std::byte* memory) {
    const uintptr_t address = reinterpret_cast<uintptr_t>(memory);
    return memory + (alignUp(address) - address);
}

}   // namespace

// `current` moves on to the first chunk with room; a new one of `capacity` when no kept one is left.
FrameBuffer::Chunk& FrameBuffer::chunkWithRoom(std::vector<Chunk>& chunks, size_t& current, size_t bytes, size_t capacity) {
    for (; current < chunks.size(); ++current)
        if (chunks[current].capacity - chunks[current].used >= bytes) return chunks[current];
    Chunk chunk;
    chunk.capacity = capacity;
    chunk.memory = std::make_unique_for_overwrite<std::byte[]>(capacity + kAlignment);   // what is handed out is written before it is read
    chunks.push_back(std::move(chunk));
    return chunks.back();
}

void* FrameBuffer::append(CommandFn run, uint32_t payloadBytes, CommandKind kind) {
    if (beforeDraw_ && (kind == CommandKind::Serial || kind == CommandKind::Draw)) runBeforeDraw();
    const size_t total = sizeof(CommandHeader) + alignUp(payloadBytes);
    assert(total <= kCommandChunkBytes);
    Chunk& chunk = chunkWithRoom(commandChunks_, commandChunk_, total, kCommandChunkBytes);
    std::byte* record = alignedStart(chunk.memory.get()) + chunk.used;
    chunk.used += total;
    last_ = new (record) CommandHeader{run, payloadBytes, static_cast<uint32_t>(kind)};
    ++commandCount_;
    commandBytes_ += total;
    return record + sizeof(CommandHeader);
}

void* FrameBuffer::allocateData(size_t bytes) {
    const size_t rounded = alignUp(std::max<size_t>(bytes, 1));
    dataBytes_ += rounded;
    if (rounded > kDataPageBytes) {
        // A page for the block alone, a kept one if one is large enough. It goes in front of the partly used page, which stays the
        // current one.
        size_t page = dataPage_;
        while (page < dataPages_.size() && (dataPages_[page].used != 0 || dataPages_[page].capacity < rounded)) ++page;
        chunkWithRoom(dataPages_, page, rounded, rounded);
        const auto first = dataPages_.begin();
        std::rotate(first + static_cast<ptrdiff_t>(dataPage_), first + static_cast<ptrdiff_t>(page), first + static_cast<ptrdiff_t>(page) + 1);
        Chunk& own = dataPages_[dataPage_++];
        own.used = rounded;
        return alignedStart(own.memory.get());
    }
    Chunk& page = chunkWithRoom(dataPages_, dataPage_, rounded, kDataPageBytes);
    void* block = alignedStart(page.memory.get()) + page.used;
    page.used += rounded;
    return block;
}

void FrameBuffer::execute(void* executor) const {
    for (const Chunk& chunk : commandChunks_) {
        const std::byte* cursor = alignedStart(chunk.memory.get());
        const std::byte* end = cursor + chunk.used;
        while (cursor < end) {
            const auto* header = reinterpret_cast<const CommandHeader*>(cursor);
            header->run(executor, cursor + sizeof(CommandHeader));
            cursor += sizeof(CommandHeader) + alignUp(header->payloadBytes);
        }
    }
}

void FrameBuffer::collect(std::vector<CommandRef>& out) const {
    out.clear();
    out.reserve(commandCount_);
    for (const Chunk& chunk : commandChunks_) {
        const std::byte* cursor = alignedStart(chunk.memory.get());
        const std::byte* end = cursor + chunk.used;
        while (cursor < end) {
            const auto* header = reinterpret_cast<const CommandHeader*>(cursor);
            out.push_back({header->run, cursor + sizeof(CommandHeader), static_cast<CommandKind>(header->reserved)});
            cursor += sizeof(CommandHeader) + alignUp(header->payloadBytes);
        }
    }
}

void FrameBuffer::recycle() { recycleUntil((std::chrono::steady_clock::time_point::max)()); }

bool FrameBuffer::recycleUntil(std::chrono::steady_clock::time_point deadline) {
    constexpr size_t kReleasesPerLook = 16;   // the clock is read once for so many
    while (released_ < retained_.size()) {
        const Retained entry = retained_[released_++];
        entry.release(entry.object);
        if (released_ % kReleasesPerLook == 0 && released_ < retained_.size() && std::chrono::steady_clock::now() >= deadline) return false;
    }
    retained_.clear();
    released_ = 0;
    preparations_.clear();
    // Keep the memory up to the cap so a steady frame allocates nothing; the first chunk and page are kept always.
    auto trim = [](std::vector<Chunk>& chunks) {
        size_t kept = 0;
        size_t index = 0;
        while (index < chunks.size() && (index == 0 || kept + chunks[index].capacity <= kRetainedBytes / 2)) kept += chunks[index++].capacity;
        chunks.resize(index);
        for (Chunk& chunk : chunks) chunk.used = 0;
    };
    trim(commandChunks_);
    trim(dataPages_);
    commandChunk_ = dataPage_ = 0;
    commandCount_ = commandBytes_ = dataBytes_ = 0;
    endsFrame_ = heldForFrame_ = false;
    last_ = nullptr;
    return true;
}

}   // namespace g64ms
