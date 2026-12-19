// A stand-in for a game DLL (FAKE_WHICH=1) and for our replacement of it (FAKE_WHICH=2), built
// by build-tests.cmd for redirecttest.cpp. The replacement exports its build list as data; the
// test writes the list over the placeholder in each copy of the file.
#include <windows.h>

#ifndef FAKE_WHICH
#error FAKE_WHICH must be 1 (the game's DLL) or 2 (ours)
#endif

extern "C" __declspec(dllexport) int G64FakeWhich() { return FAKE_WHICH; }

#if FAKE_WHICH == 2
extern "C" __declspec(dllexport) const char G64TestedBuilds[1024] = "G64-BUILD-LIST-PLACEHOLDER";
#endif
