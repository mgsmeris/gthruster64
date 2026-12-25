// RenderData: the memory LockRenderData hands out (bones, flex weights, the copies the game's studiorender.dll makes of its arguments).
//
// UnlockRenderData gives nothing back: the caller goes on reading and writing what it locked, and the game's studiorender.dll unlocks its
// bones and flex weights before it draws with them, or before a draw it queues for the render thread. Stock (materialsystem 0x38690,
// 0x38760) takes the memory in order from one of two blocks and changes over to the other when a frame ends, so what was locked stays
// until the end of the next frame. So does this, with one block more for each frame the render thread may be behind beyond stock's one.
// Aligned to 32 bytes and not cleared, as there. One thread: the one that records the context's calls.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace g64ms {

class RenderData {
public:
    // `lead`: the frames that may still be unexecuted when nextFrame is called.
    explicit RenderData(int lead = 1) : frames_(static_cast<size_t>(lead > 1 ? lead : 1) + 1) {}

    static constexpr size_t kAlignment = 32;
    static constexpr size_t kBlockBytes = 1024 * 1024;

    void* lock(int bytes) {
        const size_t wanted = (static_cast<size_t>(bytes > 0 ? bytes : 0) + kAlignment - 1) & ~(kAlignment - 1);
        Frame& frame = frames_[current_];
        while (frame.block < frame.blocks.size() && frame.blocks[frame.block].bytes - frame.used < wanted) {
            ++frame.block;
            frame.used = 0;
        }
        if (frame.block == frame.blocks.size()) {
            Block block;
            block.bytes = wanted > kBlockBytes ? wanted : kBlockBytes;
            block.memory = std::make_unique_for_overwrite<uint8_t[]>(block.bytes + kAlignment);
            frame.blocks.push_back(std::move(block));
        }
        uint8_t* data = frame.blocks[frame.block].start() + frame.used;
        frame.used += wanted;
        return data;
    }

    // Whether `data` lies in memory locked in this frame; stock (0x38380) says yes to no data at all.
    bool contains(const void* data) const {
        if (!data) return true;
        const Frame& frame = frames_[current_];
        const auto* address = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < frame.blocks.size() && i <= frame.block; ++i) {
            const uint8_t* start = frame.blocks[i].start();
            const size_t used = i == frame.block ? frame.used : frame.blocks[i].bytes;
            if (!std::less<>()(address, start) && std::less<>()(address, start + used)) return true;
        }
        return false;
    }

    // The frame has ended, and the render thread is at most `lead` behind: what was locked in the oldest one is given back. Its memory
    // is kept, but for what that frame did not need.
    void nextFrame() {
        current_ = (current_ + 1) % frames_.size();
        Frame& frame = frames_[current_];
        if (frame.blocks.size() > frame.block + 1) frame.blocks.resize(frame.block + 1);
        frame.block = 0;
        frame.used = 0;
    }

private:
    struct Block {
        std::unique_ptr<uint8_t[]> memory;
        size_t bytes = 0;
        uint8_t* start() const {
            return reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(memory.get()) + kAlignment - 1) & ~static_cast<uintptr_t>(kAlignment - 1));
        }
    };
    struct Frame {
        std::vector<Block> blocks;
        size_t block = 0;   // the one in use
        size_t used = 0;    // of it
    };
    std::vector<Frame> frames_;
    size_t current_ = 0;
};

}   // namespace g64ms
