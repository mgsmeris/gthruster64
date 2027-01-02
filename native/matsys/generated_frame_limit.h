// Holds the game back while pictures are generated between its frames, so that a real picture and a generated one can both be shown:
// faster frames would only be made and thrown away. It waits after a frame and before the next one's input is read, where a wait
// makes no input older than it was. The player's own fps_max stays in force: whichever of the two asks for the longer frame decides.
#pragma once
#include <windows.h>

#include <cstdint>

#include "../engine/frame.h"

namespace g64ms {

class GeneratedFrameLimit {
public:
    GeneratedFrameLimit() : timer_(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)) {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        secondsPerTick_ = 1.0 / static_cast<double>(frequency.QuadPart);
    }
    ~GeneratedFrameLimit() { if (timer_) CloseHandle(timer_); }
    GeneratedFrameLimit(const GeneratedFrameLimit&) = delete;
    GeneratedFrameLimit& operator=(const GeneratedFrameLimit&) = delete;

    // Game thread, at the end of a frame: returns once `shortestNanoseconds` have passed since it last returned. The first call only
    // notes the time. It sleeps and spins as the engine's own limiter does (engine/frame.h): asleep until LimiterSlackMs before the
    // end, because Windows may wake the thread late.
    void wait(uint64_t shortestNanoseconds) {
        const int64_t begun = now();
        int64_t current = begun;
        if (previous_) {
            const float shortest = static_cast<float>(static_cast<double>(shortestNanoseconds) * 1e-9);
            for (;;) {
                const float passed = static_cast<float>(static_cast<double>(current - previous_) * secondsPerTick_);
                if (passed >= shortest) break;
                if (const int ms = engineframe::LimiterSleepMs(shortest, passed)) sleep(ms);
                else YieldProcessor();
                current = now();
            }
        }
        previous_ = current;
        waitedTicks_ += current - begun;
    }
    // No limit now: the next wait starts afresh.
    void forget() { previous_ = 0; }

    // All waits so far. Game thread.
    uint64_t waitedNanoseconds() const { return static_cast<uint64_t>(static_cast<double>(waitedTicks_) * secondsPerTick_ * 1e9); }

private:
    static int64_t now() {
        LARGE_INTEGER ticks;
        QueryPerformanceCounter(&ticks);
        return ticks.QuadPart;
    }
    void sleep(int ms) const {
        if (timer_) {
            constexpr LONGLONG kDuePerMs = 10000;   // 100 ns units, negative: from now on
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>(ms) * kDuePerMs;
            if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE) && WaitForSingleObject(timer_, INFINITE) == WAIT_OBJECT_0) return;
        }
        Sleep(static_cast<DWORD>(ms));
    }

    const HANDLE timer_;   // null where Windows has no high-resolution timer: Sleep then, which rounds up to the system tick
    double secondsPerTick_ = 0;
    int64_t previous_ = 0;   // performance counter; 0: no frame to measure from
    int64_t waitedTicks_ = 0;
};

}   // namespace g64ms
