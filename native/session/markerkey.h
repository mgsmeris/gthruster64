// The marker key (F9): the player presses it when something felt bad, and the report shows the seconds before. The key is only
// looked at on its way out of the game thread's message queue: the message, and with it every bind and Lua's input functions, get it
// exactly as without us.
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

    static LRESULT CALLBACK OnKey(int code, WPARAM key, LPARAM state)
    {
        constexpr LPARAM WasDown = 1 << 30, GoesUp = LPARAM(1) << 31;
        // HC_ACTION: not for a look at the queue that leaves the key in it
        if (code == HC_ACTION && key == Key && !(state & (WasDown | GoesUp)) && wanted_()) pressed_();
        return CallNextHookEx(nullptr, code, key, state);
    }

private:
    static inline HHOOK hook_ = nullptr;
    static inline bool (*wanted_)() = nullptr;
    static inline void (*pressed_)() = nullptr;
};
}
