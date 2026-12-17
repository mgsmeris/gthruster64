// FrameBuffer: everything the game thread records for one stretch of a frame, in two arenas.
//
//  - Commands: {function, payload} records laid back to back. The render thread walks them and calls each function
//    with the executor it serves. A payload is plain data (ids, numbers, pointers to objects the buffer keeps alive).
//  - Data: stable blocks beside the commands (vertex and index data, inline blobs). A command points into one.
//
// Objects a recorded command points to are kept alive by `retain` until the render thread has executed the buffer:
// the game thread releases them when it collects the buffer, never the render thread, so reference counts stay
// plain integers owned by one thread (section 3.2 of docs/materialsystem-rewrite.md).
//
// A buffer is written by the game thread, handed over whole, read by the render thread, handed back whole. No part of
// it is shared while it is in use, so it needs no locks of its own.
#pragma once
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <memory>
#include <vector>

namespace g64ms {

// Runs one recorded command. `executor` is the object the queue was made for; `payload` is the record's data.
using CommandFn = void (*)(void* executor, const void* payload);
// Gives one retained object back (on the game thread, after the buffer has been executed).
using ReleaseFn = void (*)(void* object);

class FrameBuffer {
public:
    static constexpr size_t kAlignment = 16;
    static constexpr size_t kCommandChunkBytes = 256 * 1024;
    static constexpr size_t kDataPageBytes = 1024 * 1024;
    // Memory beyond this is returned when a buffer is recycled; a frame that needed more grows again.
    static constexpr size_t kRetainedBytes = 32 * 1024 * 1024;

    FrameBuffer() = default;
    FrameBuffer(const FrameBuffer&) = delete;
    FrameBuffer& operator=(const FrameBuffer&) = delete;

    // Appends a command and returns its payload, kAlignment-aligned and uninitialised. A payload is at most one chunk.
    void* append(CommandFn run, uint32_t payloadBytes);
    template <class Payload>
    Payload* append(CommandFn run) {
        static_assert(std::is_trivially_copyable_v<Payload>, "a payload is copied through memory and never destroyed");
        return static_cast<Payload*>(append(run, static_cast<uint32_t>(sizeof(Payload))));
    }

    // A block that stays at the same address until the buffer is recycled. Blocks over a page get a page of their own.
    void* allocateData(size_t bytes);

    // Keeps `object` for the caller until the buffer is recycled; `release` is then called once, on the game thread.
    void retain(void* object, ReleaseFn release) { retained_.push_back({object, release}); }

    // Runs every command in order. Render thread only, after the game thread published the buffer.
    void execute(void* executor) const;

    // Releases the retained objects in the order they were retained, and empties the buffer. Game thread only,
    // after the render thread finished with it.
    void recycle();

    size_t commandCount() const { return commandCount_; }
    size_t commandBytes() const { return commandBytes_; }
    size_t dataBytes() const { return dataBytes_; }
    bool empty() const { return commandCount_ == 0 && retained_.empty(); }

    // Whether the buffer ends a frame; the queue sets it when it publishes the buffer.
    bool endsFrame() const { return endsFrame_; }
    void setEndsFrame(bool endsFrame) { endsFrame_ = endsFrame; }

private:
    struct CommandHeader {
        CommandFn run;
        uint32_t payloadBytes;
        uint32_t reserved;
    };
    static_assert(sizeof(CommandHeader) == kAlignment);

    struct Chunk {
        std::unique_ptr<std::byte[]> memory;
        size_t capacity = 0;
        size_t used = 0;
    };
    struct Retained {
        void* object;
        ReleaseFn release;
    };

    Chunk& chunkWithRoom(size_t bytes);

    std::vector<Chunk> commandChunks_;
    std::vector<Chunk> dataPages_;
    std::vector<Retained> retained_;
    size_t commandCount_ = 0;
    size_t commandBytes_ = 0;
    size_t dataBytes_ = 0;
    bool endsFrame_ = false;
};

}   // namespace g64ms
