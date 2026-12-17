// Warnings the material code reports the way the stock engine's Warning() does. The host installs a sink
// (the engine log); without one the messages are dropped, and they are always counted so tests can see them.
#pragma once
#include <cstdint>

namespace g64ms {

using WarnSink = void (*)(const char* message);

void SetWarnSink(WarnSink sink);
uint32_t WarnCount();
void Warn(const char* format, ...);

}   // namespace g64ms
