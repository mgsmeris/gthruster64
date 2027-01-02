// Offline test of the limit on the game's frames while pictures are generated (generated_frame_limit.h): how exactly it keeps the time
// between two frames, that a slower frame is not held at all, and that it does not spin longer than the engine's own limiter.
#include <cstdio>

#include <algorithm>
#include <vector>

#include "generated_frame_limit.h"

namespace {

int g_failures;
void Check(bool ok, const char* what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

double milliseconds() {
    static const double perTick = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1000.0 / static_cast<double>(f.QuadPart); }();
    LARGE_INTEGER ticks;
    QueryPerformanceCounter(&ticks);
    return static_cast<double>(ticks.QuadPart) * perTick;
}
double processorMilliseconds() {
    FILETIME created, ended, kernel, user;
    GetThreadTimes(GetCurrentThread(), &created, &ended, &kernel, &user);
    const auto of = [](const FILETIME& t) { return static_cast<double>(static_cast<uint64_t>(t.dwHighDateTime) << 32 | t.dwLowDateTime) / 10000.0; };
    return of(kernel) + of(user);
}
void work(double ms) { for (const double end = milliseconds() + ms; milliseconds() < end;) YieldProcessor(); }

struct Run {
    std::vector<double> frames;   // ms from one return of the limit to the next, ascending
    double processor;             // ms a frame
    double at(double share) const { return frames[static_cast<size_t>(share * static_cast<double>(frames.size() - 1))]; }
};
Run play(g64ms::GeneratedFrameLimit& limit, double shortestMs, double workMs, int count) {
    const auto shortest = static_cast<uint64_t>(shortestMs * 1e6);
    limit.wait(shortest);
    Run run{};
    const double processorBefore = processorMilliseconds();
    double before = milliseconds();
    for (int i = 0; i < count; i++) {
        work(workMs);
        limit.wait(shortest);
        const double now = milliseconds();
        run.frames.push_back(now - before);
        before = now;
    }
    run.processor = (processorMilliseconds() - processorBefore) / count;
    std::sort(run.frames.begin(), run.frames.end());
    return run;
}

}   // namespace

int main() {
    g64ms::GeneratedFrameLimit limit;
    constexpr double kShortestMs = 1000.0 / 70, kWorkMs = 5;
    constexpr int kFrames = 700;

    const Run held = play(limit, kShortestMs, kWorkMs, kFrames);
    printf("70 fps: shortest %.3f, median %.3f, p95 %.3f, p99 %.3f, longest %.3f ms of %.3f; processor %.2f ms a frame, %.0f of them work\n", held.frames.front(),
           held.at(0.5), held.at(0.95), held.at(0.99), held.frames.back(), kShortestMs, held.processor, kWorkMs);
    constexpr double kMostError = 0.3;
    Check(held.frames.front() > kShortestMs - 0.01, "no frame is shorter than asked");
    Check(held.at(0.5) - kShortestMs < kMostError && held.at(0.95) - kShortestMs < kMostError, "19 of 20 frames are right to 0.3 ms");
    // asleep until the slack before the end, in whole milliseconds: at most one more than the slack is spun
    Check(held.processor < kWorkMs + engineframe::LimiterSlackMs + 1, "it sleeps and spins as the engine's limiter does, no longer");

    const double waitedBefore = static_cast<double>(limit.waitedNanoseconds()) / 1e6;
    const Run slow = play(limit, kShortestMs, 20, 100);   // the first call, in play, ends the frame under way
    const double waited = static_cast<double>(limit.waitedNanoseconds()) / 1e6 - waitedBefore;
    printf("50 fps of its own: median %.3f ms, %.3f ms waited\n", slow.at(0.5), waited);
    Check(slow.at(0.5) < 20.1 && waited < kShortestMs + 0.5, "a slower game, or a lower fps_max, is not held");

    limit.forget();
    const double begun = milliseconds();
    limit.wait(static_cast<uint64_t>(kShortestMs * 1e6));
    Check(milliseconds() - begun < 1, "the first frame after a pause is not held");

    printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
