// The load screen as frames: when the game thread, in the middle of a load, draws one and looks at its
// window. docs/engine-load.md section 2.5 has the design.
//
// Pacer decides at every point of a load where a frame may be drawn (the engine's step logs, a Lua file,
// a material, and the call sites of engine/loadsites.h) whether one is due, and runs the frame:
//   1. the load graph's Game nodes (load::Pump),
//   2. the engine's loading repaint,
//   3. the window's messages.
// Nothing in a frame may start a frame: the window procedure the pump dispatches into and the engine
// code the repaint runs both reach the same points, and the Pacer refuses a point while it is inside one.
//
// The time between frames follows what a frame costs: the wait after a frame is its cost times
// (1 - share) / share, between a least and a most, so a load never spends more than `share` of its
// time drawing, and the wait stays short when frames are cheap. Game thread only; nothing here reads
// a clock or calls the engine except through Env, which is what the offline tests replace.
#pragma once
#include <windows.h>
#include <algorithm>
#include <cstdint>

namespace loadframes
{
struct Config
{
    double minWaitMs;    // least time from the end of a frame to the start of the next
    double maxWaitMs;    // most
    double drawShare;    // largest part of the load's time the frames may take, 0 to 1
};

// The first loading screen of the module: a frame every 200 ms or later, 1/21 of the time at most.
inline constexpr Config SparseConfig{ 200.0, 1000.0, 1.0 / 21.0 };
// A frame 40 to 60 ms after the last one ended, so the gap between two window updates is under 100 ms while the
// items between points are short and a frame costs up to 40 ms; the frames take half of the load's time at most.
inline constexpr Config FrameConfig{ 40.0, 60.0, 0.5 };

struct Env
{
    double (*now)();            // milliseconds
    bool (*canDraw)();          // false while the renderer is inside a frame of its own
    void (*step)();             // work the game thread owes the load between two frames (the graph's Game nodes); may be null
    bool (*draw)();             // the engine's loading repaint; false when it could not draw
    void (*pump)();             // the window's messages; may be null
};

struct Stats
{
    uint32_t frames = 0;        // frames drawn
    uint32_t refused = 0;       // points reached from inside a frame
    uint32_t notDrawn = 0;      // frames the engine could not draw
    double frameMs = 0;         // time spent in frames
};

class Pacer
{
public:
    Pacer(const Env& env, const Config& config) : env_(env), config_(config) {}

    void Reconfigure(const Config& config) { config_ = config; }
    // A load begins: the first frame is due after the least wait.
    void Begin(double now) { due_ = now + config_.minWaitMs; stats_ = {}; }
    // A point of the load. True when a frame was drawn.
    bool Point()
    {
        if (inFrame_)
        {
            stats_.refused++;
            return false;
        }
        const double start = env_.now();
        if (start < due_ || !env_.canDraw()) return false;
        inFrame_ = true;
        if (env_.step) env_.step();
        const bool drawn = env_.draw();
        if (env_.pump) env_.pump();
        inFrame_ = false;
        const double end = env_.now();
        stats_.frameMs += end - start;
        due_ = end + Wait(end - start);
        if (drawn) stats_.frames++;
        else stats_.notDrawn++;
        return drawn;
    }
    bool InFrame() const { return inFrame_; }
    const Stats& GetStats() const { return stats_; }
    const Config& GetConfig() const { return config_; }

private:
    double Wait(double frameMs) const
    {
        const double share = std::clamp(config_.drawShare, 0.01, 1.0);
        return std::clamp(frameMs * (1.0 - share) / share, config_.minWaitMs, config_.maxWaitMs);
    }

    Env env_;
    Config config_;
    double due_ = 0;
    bool inFrame_ = false;
    Stats stats_;
};

// A range of window messages the pump takes and dispatches.
struct MessageRange { UINT first, last; };

// What the pump takes: the messages that keep a window usable (painting, activation, close) and the caption's mouse
// messages. Keys, the mouse inside the window, raw input and WM_QUIT stay in the queue for the engine's own loop after the
// load; the engine's window procedure only stores those events anyway. A close by system command waits too: the engine
// answers it with "quit" in the command buffer (2311EB), which the server executes inside its load (loadcommands.h).
inline constexpr MessageRange TakenMessages[] = {
    { WM_PAINT, WM_CLOSE },
    { WM_NCMOUSEMOVE, WM_NCXBUTTONDBLCLK },
    { WM_SYSCOMMAND, WM_SYSCOMMAND },
};
constexpr int MessagesPerRange = 32;

// A system command that DefWindowProc runs as a modal loop (moving, sizing, the menus): the load would stop for as long as
// the mouse or the menu is held. Stock never takes its messages during a load, so its window goes ghosted and the ghost is
// moved without the game thread.
constexpr WPARAM SystemCommandMask = 0xFFF0;   // WM_SYSCOMMAND: the low four bits are the system's own

inline bool IsModalSystemCommand(WPARAM command)
{
    switch (command & SystemCommandMask)
    {
    case SC_MOVE: case SC_SIZE: case SC_KEYMENU: case SC_MOUSEMENU: return true;
    default: return false;
    }
}

// One message taken from the queue. A caption button press is what starts DefWindowProc's modal loops, so it is not
// dispatched; the release over the close or minimise button is turned into its (non-modal) system command instead.
inline void HandleTakenMessage(const MSG& msg)
{
    switch (msg.message)
    {
    case WM_NCLBUTTONDOWN: case WM_NCLBUTTONDBLCLK: case WM_NCRBUTTONDOWN: case WM_NCRBUTTONDBLCLK:
    case WM_NCMBUTTONDOWN: case WM_NCMBUTTONDBLCLK: case WM_NCXBUTTONDOWN: case WM_NCXBUTTONDBLCLK:
    case WM_NCRBUTTONUP: case WM_NCMBUTTONUP: case WM_NCXBUTTONUP:
        return;
    case WM_NCLBUTTONUP:
        if (msg.wParam == HTCLOSE) PostMessageW(msg.hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
        else if (msg.wParam == HTMINBUTTON) PostMessageW(msg.hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
        return;
    case WM_SYSCOMMAND:
        if (IsModalSystemCommand(msg.wParam)) return;
        break;
    }
    DispatchMessageW(&msg);
}

// Looks at the thread's queue the way Windows counts as "responding" (a peek without a filter; messages
// sent by other threads are delivered by it), then, when `dispatch` is set, takes the messages above and
// dispatches those that cannot hold the thread. The caller keeps the Pacer's InFrame set around the call.
inline void PumpWindowMessages(bool dispatch)
{
    MSG msg;
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE);
    if (!dispatch) return;
    MSG close{};
    for (const MessageRange& range : TakenMessages)
        for (int n = 0; n < MessagesPerRange && PeekMessageW(&msg, nullptr, range.first, range.last, PM_REMOVE); n++)
        {
            if (msg.message == WM_SYSCOMMAND && (msg.wParam & SystemCommandMask) == SC_CLOSE) close = msg;
            else HandleTakenMessage(msg);
        }
    if (close.message) PostMessageW(close.hwnd, close.message, close.wParam, close.lParam);   // back into the queue; one is enough
}
}
