// Where a parallel run of draws ends early (docs/parallel-draw-recording.md): shared by the material system's and the shader API's
// side of a run. A run is recorded in slices, by a thread each. A slice that meets something its thread cannot do is not kept, nor are
// the slices after it, whose draws come later in the frame; the ones before it finish and are kept.
#pragma once
#include <atomic>
#include <climits>

class RunCut
{
public:
    static constexpr int NoCut = INT_MAX;

    void Reset() { first.store(NoCut, std::memory_order_relaxed); }
    // The slice cannot be kept.
    void At(int slice)
    {
        int seen = first.load(std::memory_order_relaxed);
        while (slice < seen && !first.compare_exchange_weak(seen, slice, std::memory_order_relaxed)) {}
    }
    bool Covers(int slice) const { return first.load(std::memory_order_relaxed) <= slice; }
    // The first slice not kept.
    int First() const { return first.load(std::memory_order_relaxed); }

private:
    std::atomic<int> first{ NoCut };
};
