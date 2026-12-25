// The stacks of one long frame (option long_frame_stacks, docs/long-frames.md): what each watched thread was doing while a
// single frame of the game thread ran past a limit. The engine's profiler scopes name the stage a frame spent its time in;
// they do not see a thread that was held up inside it, nor the render thread the game thread waits for.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace longframe
{
constexpr int MaxDepth = 24;      // return addresses kept of a stack
constexpr int KeyDepth = 14;      // stacks with these innermost addresses in common count as one

struct Stack
{
    int count = 0;
    uint64_t rip[MaxDepth] = {};

    bool SameAs(const Stack& other) const
    {
        const int mine = (std::min)(count, KeyDepth), theirs = (std::min)(other.count, KeyDepth);
        return mine == theirs && !memcmp(rip, other.rip, size_t(mine) * sizeof rip[0]);
    }
};

// The different stacks one thread was seen with, and how often.
class ThreadStacks
{
public:
    struct Seen
    {
        Stack stack;
        int samples;
    };

    void Add(const Stack& stack)
    {
        if (!stack.count) return;
        ++samples_;
        const auto same = std::find_if(seen_.begin(), seen_.end(), [&](const Seen& s) { return s.stack.SameAs(stack); });
        if (same != seen_.end()) ++same->samples;
        else seen_.push_back({ stack, 1 });
    }
    void Clear()
    {
        seen_.clear();
        samples_ = 0;
    }
    int Samples() const { return samples_; }

    // The `limit` most frequent stacks; equally frequent ones in the order they were first seen.
    std::vector<Seen> Top(size_t limit) const
    {
        std::vector<Seen> top = seen_;
        std::stable_sort(top.begin(), top.end(), [](const Seen& a, const Seen& b) { return a.samples > b.samples; });
        if (top.size() > limit) top.resize(limit);
        return top;
    }

private:
    std::vector<Seen> seen_;
    int samples_ = 0;
};
}
