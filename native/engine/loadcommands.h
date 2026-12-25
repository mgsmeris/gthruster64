// Console commands that reach the engine through its window, kept out of a running load.
//
// The engine's window procedure (engine.dll 230D50) appends the text of a WM_COPYDATA message from another process
// (`-hijack`) to the command buffer (185A20). Stock takes messages only in its frame loop (22B2BC), between two frames, so
// such a command never lands in the middle of a load. The message pump of our load frames (loadframes.h) must look at the
// queue, and every look delivers sent messages; no flag of PeekMessage leaves them waiting (measured). The server executes
// the whole buffer inside its load (IVEngineServer slot 128h = 175FE0 = Cbuf_Execute 185D80, called by server.dll 380FC0
// for the skill settings and 3A2190), and `map` there disconnects the client at once (1CF0E0, 217780).
//
// The two appends of the window procedure therefore go through Append: text that arrives while a load frame runs is
// held, and is appended when the engine's own loop next takes the thread's messages. A thread timer without a window does
// that: WM_TIMER is not one of the messages the pump takes, and DispatchMessage calls the timer's function itself.
// The sender gets the same answer (1) as from stock, earlier than stock would give it.
//
// Game thread only, except Install and Remove.
#pragma once
#include <windows.h>
#include <atomic>
#include <string>
#include <vector>
#include "patch.h"

namespace loadcommands
{
constexpr size_t RvaAddText = 0x185A20;
constexpr enginepatch::FunctionSite WindowProc{ 0x230DB8, 0x4BF, 0xEFD9B409F3FEA8FCull };
constexpr size_t Calls[2] = { 0x231086, 0x231092 };   // the text, then a newline

using AddTextFn = void (*)(const char* text);

inline AddTextFn g_addText;
inline bool (*g_inFrame)();                           // a load frame runs
inline std::vector<std::string> g_held;
inline std::atomic<UINT_PTR> g_timer{ 0 };            // set while text is held; written by the game thread
inline unsigned char* g_engine;                       // patched, or null
inline unsigned char* g_stub;

// Appends what is held, in the order it came.
inline void Release()
{
    if (g_timer) KillTimer(nullptr, g_timer);
    g_timer = 0;
    std::vector<std::string> held;
    held.swap(g_held);
    for (const std::string& text : held) g_addText(text.c_str());
}

inline void CALLBACK OnTimer(HWND, UINT, UINT_PTR, DWORD)
{
    if (!g_inFrame()) Release();                      // else at the timer's next turn
}

// In place of the window procedure's calls of the engine's Cbuf_AddText.
inline void Append(const char* text)
{
    if (g_inFrame())
    {
        if (!g_timer) g_timer = SetTimer(nullptr, 0, USER_TIMER_MINIMUM, OnTimer);
        if (g_timer) { g_held.emplace_back(text); return; }
    }
    if (!g_held.empty()) Release();                   // these came first
    g_addText(text);
}

// Why the engine is not the build this was written for; nullptr when it is.
inline const char* Check(const unsigned char* engine)
{
    if (!enginepatch::MatchesBuild(engine, WindowProc)) return "the window procedure differs from the known build (or is already patched)";
    for (size_t call : Calls)
        if (!enginepatch::CallsFunction(engine, call, RvaAddText)) return "the window procedure does not call what it did in the known build";
    return nullptr;
}

// Restores the calls. A thread inside the stub keeps its memory.
inline void Remove()
{
    if (!g_engine) return;
    for (size_t call : Calls)
    {
        const auto original = enginepatch::Rel32(0xE8, g_engine + call, g_engine + RvaAddText);
        const auto ours = enginepatch::Rel32(0xE8, g_engine + call, g_stub);
        enginepatch::RestoreCode(g_engine + call, ours.bytes, original.bytes, sizeof original.bytes);
    }
    g_engine = nullptr;
}

// nullptr on success, else why not. `inFrame` tells, on the game thread, whether a load frame runs.
inline const char* Install(unsigned char* engine, bool (*inFrame)())
{
    if (g_engine) return "already installed";
    if (const char* why = Check(engine)) return why;
    if (!g_stub) g_stub = enginepatch::AllocateNear(engine, enginepatch::AbsoluteJumpSize);
    if (!g_stub) return "no memory within reach of engine.dll for the stub";
    enginepatch::WriteAbsoluteJump(g_stub, reinterpret_cast<const void*>(&Append));
    g_addText = reinterpret_cast<AddTextFn>(engine + RvaAddText);
    g_inFrame = inFrame;
    g_engine = engine;
    for (size_t call : Calls)
        if (!enginepatch::WriteCode(engine + call, enginepatch::Rel32(0xE8, engine + call, g_stub).bytes, 5))
        {
            Remove();
            return "could not write a call";
        }
    return nullptr;
}
}
