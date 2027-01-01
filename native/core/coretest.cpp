// Offline test of gthruster64_core.dll: coretest.exe <path to gthruster64_core.dll>
// Checks the log (every line from many threads arrives whole and in each thread's order, flush,
// cost per line), the jobs (all run once, waits help only with urgent enough work), the slow-frame
// report of the profiler and the frame helpers (teamtest.h).
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include <fstream>
#include <sstream>
#include "g64core.h"
#include "teamtest.h"

static int g_fail;
static void Check(bool ok, const char* what) { printf("  %s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) g_fail++; }

int wmain(int argc, wchar_t** argv)
{
    if (argc < 2) { printf("usage: coretest <gthruster64_core.dll>\n"); return 2; }
    HMODULE m = LoadLibraryExW(argv[1], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) { printf("FAIL: cannot load %ls (%lu)\n", argv[1], GetLastError()); return 1; }
    auto get = reinterpret_cast<G64CoreGetFn>(GetProcAddress(m, "G64CoreGet"));
    const G64Core* c = get ? get() : nullptr;
    Check(c && c->size == sizeof(G64Core), "the core hands out its table");
    if (!c) return 1;
    if (argc > 2) return wcscmp(argv[2], L"exit") ? teamtest::FewProcessorsChild(c) : teamtest::ExitChild(c);

    // ---- log
    wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
    std::wstring path = std::wstring(tmp) + L"g64core-test.log";
    DeleteFileW(path.c_str());
    c->Log("before open: kept until the file is known");
    Check(c->LogOpen(path.c_str()), "the log file opens");
    constexpr int Threads = 8, Lines = 2000;
    LARGE_INTEGER f, t0, t1; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    std::vector<std::thread> th;
    for (int t = 0; t < Threads; t++)
        th.emplace_back([c, t] { for (int i = 0; i < Lines; i++) c->Log("t%d line %d %s", t, i, "payload-payload-payload-payload"); });
    for (auto& x : th) x.join();
    QueryPerformanceCounter(&t1);
    // the threads log side by side, so each line costs its thread the wall time over that thread's lines
    const double usPerLine = double(t1.QuadPart - t0.QuadPart) * 1e6 / double(f.QuadPart) / Lines;
    c->LogFlush();
    std::ifstream in(path); std::string s; int lines = 0, bad = 0, early = 0; int next[Threads] = {};
    while (std::getline(in, s))
    {
        lines++;
        if (s.find("before open") != std::string::npos) { early++; continue; }
        int t = -1, i = -1;
        size_t p = s.find(" t");
        if (p == std::string::npos || sscanf_s(s.c_str() + p + 2, "%d line %d", &t, &i) != 2 || t < 0 || t >= Threads) { bad++; continue; }
        if (i != next[t]) bad++;
        next[t] = i + 1;
        if (s.find("payload-payload-payload-payload") == std::string::npos) bad++;
    }
    Check(early == 1, "a line logged before the file was opened is written once");
    Check(lines == Threads * Lines + 1 && bad == 0, "16000 lines from 8 threads: all whole, each thread's in order, after one flush");
    printf("    cost per line on the calling thread: %.2f us (the old log opened, wrote and closed the file: about 180 us)\n", usPerLine);
    Check(usPerLine < 50.0, "logging costs the caller well under the old per-line file write");

    // ---- jobs
    Check(c->Workers() >= 1, "at least one worker");
    std::atomic<int> runs{0};
    G64Counter done{};
    struct Ctx { std::atomic<int>* runs; } ctx{&runs};
    for (int i = 0; i < 10000; i++) c->Submit([](void* p) { static_cast<Ctx*>(p)->runs->fetch_add(1); }, &ctx, G64Priority(i % 3), &done);
    c->Wait(&done, G64_STREAM);
    Check(runs.load() == 10000 && done.pending == 0, "10000 jobs of all priorities run once each, the wait returns after the last");

    // a frame wait must not pick up a streaming job: block every worker, queue one streaming job,
    // and wait on a frame job; the streaming job stays queued until the workers are released
    std::atomic<bool> release{false}; std::atomic<int> blocked{0}; G64Counter blockers{};
    struct B { std::atomic<bool>* release; std::atomic<int>* blocked; } b{&release, &blocked};
    for (int i = 0; i < c->Workers(); i++)
        c->Submit([](void* p) { auto* x = static_cast<B*>(p); x->blocked->fetch_add(1); while (!x->release->load()) Sleep(1); }, &b, G64_FRAME, &blockers);
    while (blocked.load() < c->Workers()) Sleep(1);
    std::atomic<int> streamRan{0}, frameRan{0}; G64Counter stream{}, frame{};
    c->Submit([](void* p) { static_cast<std::atomic<int>*>(p)->fetch_add(1); }, &streamRan, G64_STREAM, &stream);
    c->Submit([](void* p) { static_cast<std::atomic<int>*>(p)->fetch_add(1); }, &frameRan, G64_FRAME, &frame);
    c->Wait(&frame, G64_FRAME);
    Check(frameRan.load() == 1 && streamRan.load() == 0, "a frame wait runs the frame job itself and leaves the streaming job queued");
    release = true;
    c->Wait(&blockers, G64_FRAME); c->Wait(&stream, G64_STREAM);
    Check(streamRan.load() == 1, "the streaming job runs once the workers are free");

    // ---- profiler
    int a = c->ProfId("material end frame"), a2 = c->ProfId("material end frame"), d = c->ProfId("draw");
    Check(a >= 0 && a == a2 && d >= 0 && d != a, "scope ids are stable per name");
    c->ProfNameThread("game");
    c->ProfAdd(a, uint64_t(double(f.QuadPart) * 0.150));      // 150 ms
    std::thread r([c, d, &f] { c->ProfNameThread("render"); c->ProfAdd(d, uint64_t(double(f.QuadPart) * 0.040)); });
    r.join();
    c->ProfFrame(16.0, 50.0);                                   // fast frame: cleared, nothing logged
    c->ProfAdd(a, uint64_t(double(f.QuadPart) * 0.120));
    c->ProfFrame(208.6, 50.0);
    c->LogFlush();
    std::ifstream in2(path); std::string all((std::istreambuf_iterator<char>(in2)), std::istreambuf_iterator<char>());
    size_t at = all.find("slow frame 208.6 ms");
    Check(at != std::string::npos && all.find("[game] material end frame 120.0 ms", at) != std::string::npos,
          "a slow frame lists its scopes per thread, with only that frame's time");
    Check(all.find("[render] draw", at) == std::string::npos && all.find("150.0 ms") == std::string::npos,
          "time from an earlier fast frame is not carried over");
    DeleteFileW(path.c_str());

    teamtest::Run(c, argv[1], Check);

    printf("coretest: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
