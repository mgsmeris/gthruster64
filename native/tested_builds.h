// The build lock of a replacement DLL (redirect.h): the G64TestedBuilds export, a NUL-terminated list of
// "<sha256> <path from the game folder>" lines. The redirect loader serves our DLL only when the game's engine.dll,
// client.dll and the stock DLL it replaces are all listed.
//
// The list is obj\tested_builds.inc, written by gen-tested-builds.cmd from the Garry's Mod install of the computer that
// builds (the one the tests and the in-game checks run on). It names engine.dll, client.dll and every stock DLL we
// replace, so one list serves all five. Without the file (a build that never ran the script) nothing is exported and
// the redirect loader refuses the DLL, which then loads the game's own.
//
// Included once, by the source that holds each DLL's exports.
#pragma once

#if __has_include("obj/tested_builds.inc")
extern "C" __declspec(dllexport) const char G64TestedBuilds[] =
#include "obj/tested_builds.inc"
    ;
#endif
