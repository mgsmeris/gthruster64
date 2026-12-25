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

FrameBuffer::Chunk& FrameBuffer::chunkWithRoom(size_t bytes) {
    if (!commandChunks_.empty() && commandChunks_.back().capacity - commandChunks_.back().used >= bytes) return commandChunks_.back();
    Chunk chunk;
    chunk.capacity = kCommandChunkBytes;
    chunk.memory = std::make_unique_for_overwrite<std::byte[]>(chunk.capacity + kAlignment);   // every record is written before it is read
    commandChunks_.push_back(std::move(chunk));
    return commandChunks_.back();
}

void* FrameBuffer::append(CommandFn run, uint32_t payloadBytes, CommandKind kind) {
    if (beforeDraw_ && (kind == CommandKind::Serial || kind == CommandKind::Draw)) runBeforeDraw();
    const size_t total = sizeof(CommandHeader) + alignUp(payloadBytes);
    assert(total <= kCommandChunkBytes);
    Chunk& chunk = chunkWithRoom(total);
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
    if (!dataPages_.empty() && dataPages_.back().capacity - dataPages_.back().used >= rounded) {
        Chunk& page = dataPages_.back();
        void* block = alignedStart(page.memory.get()) + page.used;
        page.used += rounded;
        return block;
    }
    Chunk page;
    page.capacity = std::max(kDataPageBytes, rounded);
    page.memory = std::make_unique_for_overwrite<std::byte[]>(page.capacity + kAlignment);   // the caller fills its block
    page.used = rounded;
    void* block = alignedStart(page.memory.get());
    // A page for one big block is not offered to later blocks: it goes in front of the partly used page.
    if (rounded > kDataPageBytes && !dataPages_.empty()) dataPages_.insert(dataPages_.end() - 1, std::move(page));
    else dataPages_.push_back(std::move(page));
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

void FrameBuffer::recycle() {
    for (const Retained& entry : retained_) entry.release(entry.object);
    retained_.clear();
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
    commandCount_ = commandBytes_ = dataBytes_ = 0;
    endsFrame_ = heldForFrame_ = false;
    last_ = nullptr;
}

}   // namespace g64ms
