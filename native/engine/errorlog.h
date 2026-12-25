// The text of a fatal engine error in our log.
//
// tier0's Error formats its text, hands it to the process's output function (SpewOutputFunc) as type 3 and ends the
// process when that returns 2, by TerminateProcess (tier0 9000): no DLL is told, so a log line still queued is lost. Ours
// stands in front of the engine's function: the text of an error is on disk before the engine sees it, everything else
// is passed on untouched. Any thread.
#pragma once
#include <atomic>
#include <cstring>

namespace errorlog
{
using SpewFn = int (*)(int type, const char* text);   // tier0: SpewRetval_t (SpewType_t, const char*)
constexpr int SpewError = 3;

inline std::atomic<SpewFn> g_next{ nullptr };
inline void (*g_write)(const char* text, int length);   // returns when the line is on disk

inline int Spew(int type, const char* text)
{
    if (type == SpewError && text)
    {
        size_t length = strlen(text);
        while (length && (text[length - 1] == '\n' || text[length - 1] == '\r')) length--;
        g_write(text, static_cast<int>(length < 1500 ? length : 1500));
    }
    return g_next.load(std::memory_order_acquire)(type, text);
}

struct Tier0
{
    SpewFn (*get)();                                    // GetSpewOutputFunc
    void (*set)(SpewFn);                                // SpewOutputFunc
};

// Once the engine has set its own function (`isEngines`); false before that: ask again.
inline bool Install(const Tier0& tier0, bool (*isEngines)(SpewFn), void (*write)(const char* text, int length))
{
    const SpewFn now = tier0.get();
    if (!isEngines(now)) return false;
    g_write = write;
    g_next.store(now, std::memory_order_release);
    tier0.set(&Spew);
    return true;
}

// Puts the engine's function back unless something else has been set since.
inline void Remove(const Tier0& tier0)
{
    if (tier0.get() == &Spew) tier0.set(g_next);
}
}
