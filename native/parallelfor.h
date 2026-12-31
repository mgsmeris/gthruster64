// A loop shared with a few threads of the process's thread pool. The caller takes part, so it never waits for a
// thread to become free: whatever nobody else has taken, it does itself.
#pragma once
#include <windows.h>
#include <immintrin.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>

namespace parallelfor
{
// Half of the logical processors, the caller among them, and at most six helpers.
inline uint32_t MaxHelpers()
{
    static const uint32_t helpers = [] {
        SYSTEM_INFO system;
        GetSystemInfo(&system);
        return static_cast<uint32_t>(std::clamp(static_cast<int>(system.dwNumberOfProcessors) / 2 - 1, 0, 6));
    }();
    return helpers;
}

template <class Body>
struct Loop
{
    Body body;
    uint32_t total, step;
    unsigned rounding;                                                     // the caller's floating-point mode
    std::atomic<uint32_t> next{ 0 }, done{ 0 };

    Loop(const Body& b, uint32_t count, uint32_t stride) : body(b), total(count), step(stride), rounding(_mm_getcsr()) {}

    void Work()
    {
        for (uint32_t from; (from = next.fetch_add(step)) < total;)
        {
            const uint32_t to = (std::min)(total, from + step);
            body(from, to);
            done.fetch_add(to - from);
        }
    }
    static void CALLBACK Help(PTP_CALLBACK_INSTANCE, void* context)
    {
        const std::unique_ptr<std::shared_ptr<Loop>> loop(static_cast<std::shared_ptr<Loop>*>(context));
        const unsigned saved = _mm_getcsr();
        _mm_setcsr((*loop)->rounding);
        (*loop)->Work();
        _mm_setcsr(saved);
    }
};

// Calls body(from, to) for all of 0..total in pieces of `step` and returns when every piece is done. A helper that
// starts late finds nothing left and touches only the shared block, so `body` may refer to the caller's variables.
template <class Body>
void Run(uint32_t total, uint32_t step, uint32_t helpers, const Body& body)
{
    helpers = (std::min)({ helpers, MaxHelpers(), total ? (total - 1) / step : 0 });
    if (!helpers)
    {
        if (total) body(0, total);
        return;
    }
    const auto loop = std::make_shared<Loop<Body>>(body, total, step);
    for (uint32_t i = 0; i < helpers; i++)
    {
        auto share = std::make_unique<std::shared_ptr<Loop<Body>>>(loop);
        if (!TrySubmitThreadpoolCallback(Loop<Body>::Help, share.get(), nullptr)) break;
        share.release();
    }
    loop->Work();
    for (int spin = 0; loop->done.load() < total; spin++)
        if (spin < 4000) _mm_pause(); else SwitchToThread();
}
}
