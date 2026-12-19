#include "diag.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>

namespace g64ms {

namespace {
WarnSink g_sink = nullptr;
WarnSink g_noteSink = nullptr;
std::atomic<uint32_t> g_count{0};
constexpr size_t kMessageBytes = 512;
}   // namespace

void SetWarnSink(WarnSink sink) { g_sink = sink; }
uint32_t WarnCount() { return g_count.load(std::memory_order_relaxed); }

void Warn(const char* format, ...) {
    g_count.fetch_add(1, std::memory_order_relaxed);
    if (!g_sink) return;
    char message[kMessageBytes];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    g_sink(message);
}

void SetNoteSink(WarnSink sink) { g_noteSink = sink; }

void Note(const char* format, ...) {
    if (!g_noteSink) return;
    char message[kMessageBytes];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    g_noteSink(message);
}

void NoteUnimplemented(const char* method) { Note("not implemented, called: %s", method); }

}   // namespace g64ms
