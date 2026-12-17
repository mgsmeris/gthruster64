#include "diag.h"

#include <cstdarg>
#include <cstdio>

namespace g64ms {

namespace {
WarnSink g_sink = nullptr;
uint32_t g_count = 0;
constexpr size_t kMessageBytes = 512;
}   // namespace

void SetWarnSink(WarnSink sink) { g_sink = sink; }
uint32_t WarnCount() { return g_count; }

void Warn(const char* format, ...) {
    ++g_count;
    if (!g_sink) return;
    char message[kMessageBytes];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    g_sink(message);
}

}   // namespace g64ms
