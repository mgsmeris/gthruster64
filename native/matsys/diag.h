// Warnings the material code reports the way the stock engine's Warning() does. The host installs a sink
// (the engine log); without one the messages are dropped, and they are always counted so tests can see them.
#pragma once
#include <atomic>
#include <cstdint>

// Notes the first call of the method it stands in (see NoteUnimplemented). One relaxed load per later call.
#define G64_UNIMPLEMENTED()                                              \
    do {                                                                 \
        static std::atomic<bool> noted{false};                           \
        if (!noted.load(std::memory_order_relaxed)) {                    \
            noted.store(true, std::memory_order_relaxed);                \
            ::g64ms::NoteUnimplemented(__FUNCTION__);                    \
        }                                                                \
    } while (0)

namespace g64ms {

using WarnSink = void (*)(const char* message);

void SetWarnSink(WarnSink sink);
uint32_t WarnCount();
void Warn(const char* format, ...);

// A line for the module's log only, not the game's console: what the material system did or was asked for, for whoever reads the log
// after a problem. Without a sink the notes are dropped.
void SetNoteSink(WarnSink sink);
void Note(const char* format, ...);

// The first call of a method the stock DLL implements and this one does not yet, by name. Use G64_UNIMPLEMENTED() in the method.
void NoteUnimplemented(const char* method);

}   // namespace g64ms
