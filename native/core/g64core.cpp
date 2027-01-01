// gthruster64_core.dll: the shared log, job scheduler and frame profiler (g64core.h).
#include <windows.h>
#include <synchapi.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>
#include <algorithm>
#include "g64core.h"
#include "frameteam.h"

namespace
{
// ================================================================== log
// Callers format and timestamp a line, then append it to g_pending under a short lock. The writer
// thread swaps that buffer out every WriterIntervalMs and writes it with one WriteFile, on a handle
// opened once for appending. Writes are serialised by g_writeLock, so the file keeps the order in
// which lines were logged. Both buffers keep their capacity, so a steady log allocates nothing.
constexpr size_t MaxLineBytes = 2048;
constexpr DWORD WriterIntervalMs = 10;

SRWLOCK g_pendingLock = SRWLOCK_INIT;
// Lines not yet taken by a writer (g_pendingLock). Never destroyed: at process exit this DLL's static
// destructors can run before another module's DLL_PROCESS_DETACH calls LogExitDrain.
std::string& g_pending = *new std::string;

SRWLOCK g_writeLock = SRWLOCK_INIT;
std::string g_writing;                  // the batch being written (g_writeLock)

std::atomic<HANDLE> g_file{INVALID_HANDLE_VALUE};
INIT_ONCE g_writerOnce = INIT_ONCE_STATIC_INIT;

// Takes everything appended so far and writes it. The caller holds g_writeLock. Lines logged before
// LogOpen stay queued until the file is known.
void WritePending()
{
    const HANDLE file = g_file.load();
    if (file == INVALID_HANDLE_VALUE) return;
    AcquireSRWLockExclusive(&g_pendingLock);
    g_writing.swap(g_pending);
    ReleaseSRWLockExclusive(&g_pendingLock);
    if (g_writing.empty()) return;
    DWORD written = 0;
    WriteFile(file, g_writing.data(), DWORD(g_writing.size()), &written, nullptr);
    g_writing.clear();
}

DWORD WINAPI LogWriterThread(void*)
{
    SetThreadDescription(GetCurrentThread(), L"gthruster64 log");
    for (;;)
    {
        Sleep(WriterIntervalMs);
        AcquireSRWLockExclusive(&g_writeLock);
        WritePending();
        ReleaseSRWLockExclusive(&g_writeLock);
    }
}

BOOL CALLBACK StartLogWriter(PINIT_ONCE, void*, void**)
{
    if (HANDLE thread = CreateThread(nullptr, 0, LogWriterThread, nullptr, 0, nullptr)) CloseHandle(thread);
    return TRUE;
}

bool LogOpen(const wchar_t* path)
{
    if (g_file.load() != INVALID_HANDLE_VALUE) return true;
    const HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    HANDLE expected = INVALID_HANDLE_VALUE;
    if (!g_file.compare_exchange_strong(expected, file)) CloseHandle(file);
    return true;
}

void LogV(const char* fmt, va_list args)
{
    InitOnceExecuteOnce(&g_writerOnce, StartLogWriter, nullptr, nullptr);
    char line[MaxLineBytes];
    SYSTEMTIME now;
    GetLocalTime(&now);
    const int stamp = snprintf(line, sizeof line, "%02d:%02d:%02d.%03d ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    const size_t textRoom = sizeof line - size_t(stamp) - 1;     // one byte stays free for the '\n'
    const int text = vsnprintf(line + stamp, textRoom, fmt, args);
    size_t length = size_t(stamp) + (text < 0 ? 0 : (std::min)(size_t(text), textRoom - 1));
    line[length++] = '\n';

    AcquireSRWLockExclusive(&g_pendingLock);
    g_pending.append(line, length);
    ReleaseSRWLockExclusive(&g_pendingLock);
}

void Log(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LogV(fmt, args);
    va_end(args);
}

// One pass under g_writeLock is enough: whatever was appended before it is either written already or
// taken by this pass.
void LogFlush()
{
    AcquireSRWLockExclusive(&g_writeLock);
    WritePending();
    ReleaseSRWLockExclusive(&g_writeLock);
}

// Process exit: every other thread is gone and may have died holding a lock, so nothing here waits.
// A batch the writer had taken but not yet written is lost with it.
void LogExitDrain()
{
    const HANDLE file = g_file.load();
    if (file == INVALID_HANDLE_VALUE || !TryAcquireSRWLockExclusive(&g_pendingLock)) return;
    DWORD written = 0;
    if (!g_pending.empty()) WriteFile(file, g_pending.data(), DWORD(g_pending.size()), &written, nullptr);
    g_pending.clear();
    ReleaseSRWLockExclusive(&g_pendingLock);
}

// ================================================================== jobs
// One queue per priority under one lock. Workers start on the first Submit, never from DllMain.
// A wait wakes when its counter reaches zero, and at least this often to help with newly queued jobs.
constexpr DWORD HelpPollMs = 1;

struct Job { G64JobFn fn; void* ctx; G64Counter* done; };
std::deque<Job> g_q[G64_PRIORITIES];
SRWLOCK g_qLock = SRWLOCK_INIT;
CONDITION_VARIABLE g_qCv = CONDITION_VARIABLE_INIT;
INIT_ONCE g_workersOnce = INIT_ONCE_STATIC_INIT;
int g_workers = 1;

// Takes the oldest job of the most urgent non-empty queue, up to priority `leastUrgent`.
bool PopLocked(int leastUrgent, Job& out)
{
    for (int p = 0; p <= leastUrgent; p++)
    {
        if (g_q[p].empty()) continue;
        out = g_q[p].front();
        g_q[p].pop_front();
        return true;
    }
    return false;
}

// The counter may belong to a waiter that returns as soon as it reads zero, so the wake only uses its
// address (a stale address at worst wakes another waiter early, which WaitOnAddress allows).
void Run(const Job& job)
{
    job.fn(job.ctx);
    if (job.done && InterlockedDecrement(&job.done->pending) == 0) WakeByAddressAll(const_cast<long*>(&job.done->pending));
}

DWORD WINAPI Worker(void* index)
{
    wchar_t name[48];
    swprintf_s(name, L"gthruster64 worker %d", int(reinterpret_cast<intptr_t>(index)));
    SetThreadDescription(GetCurrentThread(), name);
    for (;;)
    {
        Job job;
        AcquireSRWLockExclusive(&g_qLock);
        while (!PopLocked(G64_PRIORITIES - 1, job)) SleepConditionVariableSRW(&g_qCv, &g_qLock, INFINITE, 0);
        ReleaseSRWLockExclusive(&g_qLock);
        Run(job);
    }
}

// Two logical processors stay free for the game and render threads.
constexpr int ProcessorsLeftFree = 2;

BOOL CALLBACK StartWorkers(PINIT_ONCE, void*, void**)
{
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    g_workers = (std::max)(1, int(system.dwNumberOfProcessors) - ProcessorsLeftFree);
    for (int i = 0; i < g_workers; i++)
        if (HANDLE thread = CreateThread(nullptr, 0, Worker, reinterpret_cast<void*>(intptr_t(i)), 0, nullptr)) CloseHandle(thread);
    return TRUE;
}

int Workers()
{
    InitOnceExecuteOnce(&g_workersOnce, StartWorkers, nullptr, nullptr);
    return g_workers;
}

void Submit(G64JobFn fn, void* ctx, G64Priority prio, G64Counter* done)
{
    InitOnceExecuteOnce(&g_workersOnce, StartWorkers, nullptr, nullptr);
    if (prio < G64_FRAME || prio >= G64_PRIORITIES) prio = G64_STREAM;
    if (done) InterlockedIncrement(&done->pending);
    AcquireSRWLockExclusive(&g_qLock);
    g_q[prio].push_back(Job{fn, ctx, done});
    ReleaseSRWLockExclusive(&g_qLock);
    WakeConditionVariable(&g_qCv);
}

void Wait(G64Counter* done, G64Priority help)
{
    if (!done) return;
    for (;;)
    {
        long left = done->pending;
        if (left <= 0) return;
        Job job;
        AcquireSRWLockExclusive(&g_qLock);
        const bool got = PopLocked(help, job);
        ReleaseSRWLockExclusive(&g_qLock);
        if (got)
            Run(job);
        else
            WaitOnAddress(&done->pending, &left, sizeof left, HelpPollMs);
    }
}

// ================================================================== profiler
// Per thread and scope, ticks summed since the last frame mark (relaxed atomics: the report is a
// snapshot, a few microseconds of a running scope may land in the next frame).
constexpr int MaxThreads = 64, MaxIds = 256;
constexpr double ReportMinScopeMs = 0.5;     // smaller scopes are left out of a slow-frame line
std::atomic<uint64_t> g_acc[MaxThreads][MaxIds];
std::atomic<int> g_threads{0}, g_ids{0};
char g_threadName[MaxThreads][40];
bool g_threadNamed[MaxThreads];
char g_idName[MaxIds][64];
SRWLOCK g_idLock = SRWLOCK_INIT;
thread_local int t_slot = -1;

int Slot()
{
    if (t_slot >= 0) return t_slot;
    const int s = g_threads.fetch_add(1);
    if (s >= MaxThreads) return t_slot = MaxThreads;     // over the limit: not counted
    snprintf(g_threadName[s], sizeof g_threadName[s], "thread %lu", GetCurrentThreadId());
    return t_slot = s;
}

int ProfId(const char* name)
{
    if (!name) return -1;
    AcquireSRWLockExclusive(&g_idLock);
    const int n = g_ids.load();
    int found = -1;
    for (int i = 0; i < n && found < 0; i++)
        if (!strcmp(g_idName[i], name)) found = i;
    if (found < 0 && n < MaxIds)
    {
        strncpy_s(g_idName[n], name, _TRUNCATE);
        found = n;
        g_ids.store(n + 1, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_idLock);
    return found;
}

void ProfAdd(int id, uint64_t ticks)
{
    const int s = Slot();
    if (s >= MaxThreads || id < 0 || id >= MaxIds) return;
    g_acc[s][id].fetch_add(ticks, std::memory_order_relaxed);
}

void ProfNameThread(const char* name)
{
    const int s = Slot();
    if (s >= MaxThreads || !name || g_threadNamed[s]) return;
    strncpy_s(g_threadName[s], name, _TRUNCATE);
    g_threadNamed[s] = true;
}

void ProfFrame(double frameMs, double slowMs)
{
    static double toMs = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1000.0 / double(f.QuadPart); }();
    const int threads = (std::min)(g_threads.load(), MaxThreads);
    const int ids = g_ids.load(std::memory_order_acquire);
    const bool slow = frameMs >= slowMs;
    struct Item { double ms; int thread, id; };
    std::vector<Item> items;
    for (int t = 0; t < threads; t++)
        for (int i = 0; i < ids; i++)
        {
            // most scopes are idle in a frame: a plain read spares them the locked exchange
            if (g_acc[t][i].load(std::memory_order_relaxed) == 0) continue;
            const uint64_t ticks = g_acc[t][i].exchange(0, std::memory_order_relaxed);
            if (slow) items.push_back(Item{double(ticks) * toMs, t, i});
        }
    if (!slow) return;
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.ms > b.ms; });
    // The line stays under the log's line limit; an entry is at most about 130 characters.
    constexpr int EntryRoom = 140;
    char line[MaxLineBytes - EntryRoom];
    int n = snprintf(line, sizeof line, "slow frame %.1f ms, scopes:", frameMs);
    for (const Item& item : items)
    {
        if (item.ms < ReportMinScopeMs || n > int(sizeof line) - EntryRoom) break;
        n += snprintf(line + n, sizeof line - size_t(n), " [%s] %s %.1f ms;", g_threadName[item.thread], g_idName[item.id], item.ms);
    }
    if (items.empty()) snprintf(line + n, sizeof line - size_t(n), " none recorded");
    Log("%s", line);
}

std::atomic<uint32_t> g_patchState{0};

void SetPatchState(uint32_t bit, bool installed)
{
    if (installed) g_patchState.fetch_or(bit, std::memory_order_release);
    else g_patchState.fetch_and(~bit, std::memory_order_release);
}

uint32_t PatchState() { return g_patchState.load(std::memory_order_acquire); }

std::atomic<unsigned long> g_gameThread{0};
G64FileReads g_gameReads{};      // the game thread's

void SetGameThread(unsigned long threadId) { g_gameThread.store(threadId, std::memory_order_relaxed); }
bool OnGameThread() { return g_gameThread.load(std::memory_order_relaxed) == GetCurrentThreadId(); }
void CountGameRead(uint64_t bytes, uint64_t ticks)
{
    g_gameReads.reads++;
    g_gameReads.bytes += bytes;
    g_gameReads.ticks += ticks;
}
void GameReads(G64FileReads* totals) { *totals = g_gameReads; }

// ================================================================== frame helpers
// Never destroyed: the helpers use it until the process is gone.
frameteam::Team& g_team = *new frameteam::Team;
INIT_ONCE g_teamOnce = INIT_ONCE_STATIC_INIT;

// Creating threads takes a while, so a worker does it; until they run, loops run on the caller alone.
BOOL CALLBACK StartTeam(PINIT_ONCE, void*, void**)
{
    if (g_team.Plan(ProfAdd, ProfNameThread) > 0) Submit([](void*) { g_team.StartHelpers(); }, nullptr, G64_LOAD, nullptr);
    return TRUE;
}

int TeamThreads()
{
    InitOnceExecuteOnce(&g_teamOnce, StartTeam, nullptr, nullptr);
    return g_team.Planned() + 1;
}

int TeamRun(const G64Loop* loop)
{
    InitOnceExecuteOnce(&g_teamOnce, StartTeam, nullptr, nullptr);
    return g_team.Run(*loop);
}

void TeamFrameBegin() { g_team.Begin(); }
void TeamFrameEnd() { g_team.End(); }
void TeamRest(bool rest) { g_team.Rest(rest); }
void TeamRead(G64TeamStats* stats) { g_team.Read(*stats); }

void TeamPlace()
{
    InitOnceExecuteOnce(&g_teamOnce, StartTeam, nullptr, nullptr);
    g_team.Place();
}

const G64Core g_core = {
    sizeof(G64Core),
    LogOpen, Log, LogV, LogFlush,
    Workers, Submit, Wait,
    ProfId, ProfAdd, ProfNameThread, ProfFrame,
    LogExitDrain,
    SetPatchState, PatchState,
    SetGameThread, OnGameThread, CountGameRead, GameReads,
    TeamThreads, TeamRun, TeamFrameBegin, TeamFrameEnd, TeamRest, TeamPlace, TeamRead,
};
}  // namespace

extern "C" __declspec(dllexport) const G64Core* G64CoreGet() { return &g_core; }

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID)
{
    // Pinned: the writer and the workers run this DLL's code, so it must never be unloaded under them.
    if (reason == DLL_PROCESS_ATTACH)
    {
        HMODULE pinned;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(self), &pinned);
    }
    // Pinned, so a detach only comes at process exit, when the other threads are already gone.
    if (reason == DLL_PROCESS_DETACH)
    {
        g_team.Close();
        LogExitDrain();
    }
    return TRUE;
}
