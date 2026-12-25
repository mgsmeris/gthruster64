// The marker key (F9): the player presses it when something felt bad, and the report shows the seconds before. The key is taken out of
// the game thread's message queue before the engine or Lua can see it, and only while a session is recorded; config_default.cfg
// binds nothing to it.
#pragma once
#include <windows.h>

namespace session
{
class MarkerKey
{
public:
    static constexpr WPARAM Key = VK_F9;

    // The game thread, whose window gets the keys. `wanted` is asked, and `pressed` called, on that thread.
    static bool Install(bool (*wanted)(), void (*pressed)())
    {
        wanted_ = wanted;
        pressed_ = pressed;
        hook_ = SetWindowsHookExW(WH_KEYBOARD, OnKey, nullptr, GetCurrentThreadId());
        return hook_ != nullptr;
    }
    static void Remove()
    {
        if (hook_) UnhookWindowsHookEx(hook_);
        hook_ = nullptr;
    }

private:
    static LRESULT CALLBACK OnKey(int code, WPARAM key, LPARAM state)
    {
        if (code < 0 || key != Key || !wanted_()) return CallNextHookEx(nullptr, code, key, state);
        constexpr LPARAM WasDown = 1 << 30, GoesUp = LPARAM(1) << 31;
        if (code == HC_ACTION && !(state & (WasDown | GoesUp))) pressed_();     // not for a look at the queue that leaves the key in it
        return 1;       // the window never gets it
    }
    static inline HHOOK hook_ = nullptr;
    static inline bool (*wanted_)() = nullptr;
    static inline void (*pressed_)() = nullptr;
};
}
