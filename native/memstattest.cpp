// The memory line (memstat.h): its schedule, the Lua heap's hand-over and what a line costs.
#include "memstat.h"

int main()
{
    int failed = 0;
    auto check = [&](bool ok, const char* what) { printf("%s: %s\n", ok ? "ok" : "FAIL", what); if (!ok) failed++; };

    memstat::Schedule schedule(1000);
    bool lua = false;
    check(!schedule.Due(1000 + memstat::IntervalMs - 1, lua) && !memstat::LuaHeapAsked(), "nothing before 60 s");
    ULONGLONG now = 1000 + memstat::IntervalMs;
    check(!schedule.Due(now, lua) && memstat::LuaHeapAsked(), "at 60 s the game thread is asked first");
    memstat::AnswerLuaHeap(123u << 20);
    check(schedule.Due(now + 100, lua) && lua && !memstat::LuaHeapAsked(), "the line follows the answer");
    check(!schedule.Due(now + memstat::IntervalMs, lua), "the next one is 60 s after the last line");
    schedule.MapChanged(now + 200);
    check(!schedule.Due(now + 200 + memstat::AnswerMs - 1, lua), "a map change waits for the answer");
    check(schedule.Due(now + 200 + memstat::AnswerMs, lua) && !lua && !memstat::LuaHeapAsked(), "and goes out without it after 2 s");

    LoadLibraryW(L"dxgi.dll");
    memstat::VideoMemoryReader reader;
    const memstat::VideoMemory video = reader.Read(0);
    check(video.known && video.budget > 0, "video memory and its budget are read");
    check(!memstat::VideoMemoryReader().Read(~0ull).known, "an adapter that does not exist gives no figures");
    memstat::OwnPools own;
    own.renderer = { 0, 900ull << 20, 768ull << 20, 64ull << 20, 48ull << 20 };
    own.largeBlocksLive = 300ull << 20;
    char line[512];
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    for (int i = 0; i < 100; i++) memstat::Describe(line, sizeof line, "every 60 s", true, 123u << 20, reader.Read(0), own);
    QueryPerformanceCounter(&end);
    printf("%s\n", line);
    printf("one line: %.0f us, on the module's own thread\n", double(end.QuadPart - start.QuadPart) * 1e6 / double(frequency.QuadPart) / 100);
    check(strstr(line, "client Lua heap 123.0 MB") && strstr(line, "textures 900 MB (shared heaps 768), meshes 64, uploads 48, large blocks 300"), "the line has every figure");
    printf(failed ? "FAIL\n" : "PASS\n");
    return failed;
}
