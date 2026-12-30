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
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <memory>
#include <utility>
#include <vector>

namespace g64ms {

// Runs one recorded command. `executor` is the object the queue was made for; `payload` is the record's data.
using CommandFn = void (*)(void* executor, const void* payload);
// Gives one retained object back (on the game thread, after the buffer has been executed).
using ReleaseFn = void (*)(void* object);

// What a command may do in a parallel draw run (parallel_draws.h). Serial: anything, on the render thread alone, between runs (the
// default). State: changes only the executing context's own state and the shader API's draw state. Draw: a draw of that state.
// Slot: a model draw's commands, which its owner tells the weight of once the game thread has filled them.
enum class CommandKind : uint8_t { Serial, State, Draw, Slot };

struct CommandRef {
    CommandFn run;
    const void* payload;
    CommandKind kind;
};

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
    void* append(CommandFn run, uint32_t payloadBytes, CommandKind kind = CommandKind::Serial);
    template <class Payload>
    Payload* append(CommandFn run, CommandKind kind = CommandKind::Serial) {
        static_assert(std::is_trivially_destructible_v<Payload>, "a payload is never destroyed");
        return static_cast<Payload*>(append(run, static_cast<uint32_t>(sizeof(Payload)), kind));
    }

    // A block that stays at the same address until the buffer is recycled, uninitialised. Blocks over a page get a page of their own.
    void* allocateData(size_t bytes);

    // The command appended last may run in a parallel draw run as `kind`.
    void markLast(CommandKind kind) {
        if (last_) last_->reserved = static_cast<uint32_t>(kind);
    }
    // Has `fn(context)` run once before the next command that is appended as Serial or Draw, and before the buffer is published: what it
    // appends then goes in front of whatever draws or changes where is drawn. A Slot's owner calls runBeforeDraw itself.
    void setBeforeDraw(void (*fn)(void* context), void* context) {
        beforeDraw_ = fn;
        beforeDrawContext_ = context;
    }
    void runBeforeDraw() {
        if (const auto fn = std::exchange(beforeDraw_, nullptr)) fn(beforeDrawContext_);
    }
    // Every command in order, for an executor that runs them itself.
    void collect(std::vector<CommandRef>& out) const;

    // Keeps `object` for the caller until the buffer is recycled; `release` is then called once, on the game thread.
    void retain(void* object, ReleaseFn release) { retained_.push_back({object, release}); }

    // Has `fn(executor, object)` run on the render thread before the buffer's first command: what its draws need made, which a parallel
    // run cannot make. `object` must live as long as the buffer (retain).
    using PrepareFn = void (*)(void* executor, void* object);
    void prepareFirst(PrepareFn fn, void* object) { preparations_.push_back({object, fn}); }
    void runPreparations(void* executor) const {
        for (const Preparation& entry : preparations_) entry.fn(executor, entry.object);
    }

    // Runs every command in order. Render thread only, after the game thread published the buffer.
    void execute(void* executor) const;

    // Releases the retained objects in the order they were retained, and empties the buffer. Game thread only,
    // after the render thread finished with it.
    void recycle();
    // The same until `deadline`: false when objects are left, and the next call of either goes on with those.
    bool recycleUntil(std::chrono::steady_clock::time_point deadline);

    size_t commandCount() const { return commandCount_; }
    size_t commandBytes() const { return commandBytes_; }
    size_t dataBytes() const { return dataBytes_; }
    bool empty() const { return commandCount_ == 0 && retained_.empty(); }

    // Whether the buffer ends a frame; the queue sets it when it publishes the buffer.
    bool endsFrame() const { return endsFrame_; }
    void setEndsFrame(bool endsFrame) { endsFrame_ = endsFrame; }
    // The number of the frame it was published for. A buffer marked holdForFrame has data or objects later buffers of the frame use too:
    // it is not recycled before they have run.
    uint64_t frame() const { return frame_; }
    void setFrame(uint64_t frame) { frame_ = frame; }
    bool heldForFrame() const { return heldForFrame_; }
    void holdForFrame() { heldForFrame_ = true; }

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

    struct Preparation {
        void* object;
        PrepareFn fn;
    };

    static Chunk& chunkWithRoom(std::vector<Chunk>& chunks, size_t& current, size_t bytes, size_t capacity);

    CommandHeader* last_ = nullptr;

    // The chunks before the current one are full, those after it are empty: kept from an earlier recording.
    std::vector<Chunk> commandChunks_;
    std::vector<Chunk> dataPages_;
    size_t commandChunk_ = 0;
    size_t dataPage_ = 0;
    std::vector<Retained> retained_;
    size_t released_ = 0;        // so many of retained_, from its start, are released: recycleUntil stopped there
    std::vector<Preparation> preparations_;
    size_t commandCount_ = 0;
    size_t commandBytes_ = 0;
    size_t dataBytes_ = 0;
    bool endsFrame_ = false;
    bool heldForFrame_ = false;
    uint64_t frame_ = 0;
    void (*beforeDraw_)(void*) = nullptr;
    void* beforeDrawContext_ = nullptr;
};

}   // namespace g64ms
