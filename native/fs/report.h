// Diagnostics that must not depend on the game's logging: this DLL is loaded before and outside of it.
#pragma once

namespace g64fs {

// Writes one line to the game console through tier0's Warning when tier0 is loaded, to stderr otherwise,
// and to the debugger in both cases.
void report(const char* format, ...);

}   // namespace g64fs
