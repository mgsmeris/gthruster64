// What the Lua cost recorder (luacost.h) hands to the session recorder: plain types, no VM headers.
//
// Every function here runs on the game thread, outside any Lua call. None enters Lua, takes a lock
// or allocates.
//
// Names of events and messages can hold a player's name. One is shown only when the engine itself has
// it, or once it was seen in more than 20 of the engine's calls and for over a second; what it cost
// before, and what all others cost, is in rows named "other names".
//
// "Exact" below: in one frame of ExactTimesOneFrameIn, chosen at random, every call is counted and timed.
// Of rows whose calls take less than about 1 us only one call in 32 is timed, and the others count as
// the average of those. In the other frames the time of these rows is sampled too. A total's times are
// the sum of both, its calls those of the exact frames times ExactTimesOneFrameIn.
#pragma once
#include <cstdint>

namespace luacost
{
constexpr uint32_t ExactTimesOneFrameIn = 8;

enum class Realm : uint8_t { Client, Server, Menu, Count };

enum class Kind : uint8_t
{
    Hook,         // name: the event. The whole hook.Call as the engine runs it, every handler included; exact
    Handler,      // name: the event, source and line: the function the hook library called for it; sampled
    NetMessage,   // name: the message, source and line: its receiver; sampled
    Timer,        // source and line: the timer's function; exact
    Panel,        // name: the panel function (Paint, Think, ...), source and line: that function; exact
    Entity,       // the same for an entity's or weapon's function; exact
    Other,        // every other Lua function the engine called; exact
    CFunction,    // name: the C function, as util.TraceLine; time sampled, calls counted only when `counted`
    Function,     // source and line: a Lua function; sampled
    File,         // source: everything that ran in one file, with the C functions it called; sampled
    Collector,    // garbage collection; exact
    Compiler,     // recording and compiling traces; exact
    Count
};

struct Row
{
    const char* name;       // "" when the kind has none. Never freed or changed while the process lives
    const char* source;     // chunk name as "@addons/x/lua/autorun/y.lua", "" for none; kept likewise
    int32_t line;           // first line of the function, 0 for none
    uint32_t id;            // stable for one {realm, kind, name, source, line}; below MaxRows
    Kind kind;
    Realm realm;
    bool counted;           // calls were counted and worstNs is the longest call that was timed or sampled; else both are 0
    uint8_t lastAbort;      // Function: why its last trace was given up (LuaJIT's TraceError + 1), 0 = never
    uint32_t samples;       // samples that found it on the stack; error of the sampled times is about 1/sqrt(samples)
    uint64_t calls;         // FrameRows: 0 in a frame without exact times. Of a CFunction: since the recorder found it expensive enough to count
    uint64_t inclusiveNs, exclusiveNs;
    uint64_t worstNs;       // the longest single call
    uint64_t interpretedNs; // part of exclusiveNs that ran in the interpreter; sampled rows of Lua code only
    uint64_t allocBytes;    // memory its own code asked for, sampled
    bool namedByPlace;      // CFunction: no name of it was found, and `name` is the module and the offset of its code
};

constexpr uint32_t MaxRows = 8192;

// Turns recording on and off. False when the new VM is not in this process.
bool Start();
void Stop();
bool On();

// While resting no samples are asked for, so the timer leaves the game thread and the other
// processors alone. For the time nobody takes the rows (the menu). Exact times and counts go on.
void Rest(bool resting);

// At the end of every frame: closes the frame whose rows FrameRows returns.
void EndFrame();

// Rows of the last closed frame, largest exclusiveNs first; every value is of that frame alone.
uint32_t FrameRows(Row* out, uint32_t capacity);

// All rows, cumulative from Start to the last EndFrame; worstNs is since the last call with resetWorst.
uint32_t Snapshot(Row* out, uint32_t capacity, bool resetWorst);

// Bytes the recorded Lua states asked for since Start.
uint64_t AllocatedBytes();

// Changes whenever the cumulative values start over (Start, or a Lua state made again).
uint32_t Generation();
}
