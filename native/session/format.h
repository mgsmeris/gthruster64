// The session file (*.g64s): what the game recorded of one stay on a map or server. Written by session/file.h, read by
// SessionFile.cs of gthruster64.exe. Little-endian throughout.
//
// The file is a header and blocks, only ever appended to, so what a crash cuts off is the last block. A reader stops at the first
// block that is short, has another magic or a wrong checksum; everything before it counts.
//
// The three tables (frames, presents, seconds) name their own columns in a Columns block at the start: a reader looks columns up by
// name, so columns can be added without a new version. A table's cells are 32-bit; a block holds them column by column, and of each
// column first the lowest bytes of all rows, then the next ones, which is what makes them compress well.
//
// Names, stacks and Lua rows are written once, when first used, and referred to by number.
#pragma once
#include <cstddef>
#include <cstdint>
#include "stages.h"

namespace session
{
constexpr uint32_t FileMagic = 0x53343647;      // "G64S"
constexpr uint32_t BlockMagic = 0x42343647;     // "G64B"
constexpr uint32_t FormatVersion = 1;
inline constexpr wchar_t FileExtension[] = L".g64s";

struct FileHeader
{
    uint32_t magic = FileMagic, version = FormatVersion;
    int64_t startedUtc = 0;     // FILETIME
};
struct BlockHeader
{
    uint32_t magic = BlockMagic;
    uint16_t type = 0, flags = 0;
    uint32_t stored = 0;        // bytes that follow
    uint32_t length = 0;        // bytes once unpacked
    uint32_t checksum = 0;      // Checksum of the stored bytes
};
static_assert(sizeof(FileHeader) == 16 && sizeof(BlockHeader) == 20);
constexpr uint16_t FlagCompressed = 1;          // XPRESS with Huffman, a raw block of the Windows Compression API

inline uint32_t Checksum(const void* data, size_t size)     // FNV-1a
{
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < size; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

constexpr uint8_t UnknownStage = 0xFF;          // of a moment: the profiler's scopes were not recorded then

// Strings in payloads: u16 length, then UTF-8 bytes.
enum class BlockType : uint16_t
{
    Info = 1,       // text, "key=value" lines: version, options in use, clock and cost figures. Later ones add to or replace earlier ones.
                    // A stay that takes several files: "part" in every file after the first, "next_part" in every one that is followed
    Columns = 2,    // u8 table, u16 count, {string name, u8 unit}
    Rows = 3,       // u8 table, u32 rows, then the cells
    Names = 4,      // {u32 id, string}
    Stacks = 5,     // {u32 id, u8 depth, u64 address[depth]}, innermost first
    Modules = 6,    // {u64 base, u32 size, u32 timestamp, string path}: a full list; the later one counts from there on
    LuaRows = 7,    // {u32 id, u8 kind, u8 realm, u8 counted, u32 name, u32 source, i32 line}; ids are this file's
    LuaSecond = 8,  // u32 time, u32 rows, {u32 row, LuaCells}: what each row did since the block before
    SlowFrame = 9,  // see SlowFrameHeader
    Event = 10,     // u32 time, u8 EventKind, string text
    GpuPasses = 11, // u32 time, u32 frames, u16 count, {u32 name, u32 time per frame}: sampled frames since the block before
    End = 12,       // empty: the session was closed, not cut off
    Sources = 13,   // u32 time, u8 count, {string name, string label, u8 SourceState, u32 what came, string reason}: the last one counts
    Moments = 14,   // {u32 time, u8 stage, u32 name, u32 stack}: what the game thread was in at moments chosen at random during play
    GameThread = 15 // GameThreadCells: the game thread while a slow frame was sampled; after that frame's SlowFrame block
};

enum class EventKind : uint8_t
{
    Marker = 1,     // the player pressed the marker key
    State = 2,      // text: "loading", "playing", "menu"
    Note = 3
};

// Units of columns. Times are in 0.1 us unless said otherwise.
enum class Unit : uint8_t { Count, Time, Bytes, Flags, Moment /* 10 us since the session's start */, Signed };
constexpr double TimeUnitsPerMs = 10000, MomentsPerMs = 100;

struct Column { const char* name; Unit unit; };
enum class Table : uint8_t { Frames = 1, Presents = 2, Seconds = 3 };

// ---- one row per frame of the game thread
namespace frame
{
enum : uint32_t
{
    Loading = 1, MenuOpen = 2, Unfocused = 4,       // not play: listed apart
    NoStages = 8,           // the engine profiler's scopes of this frame are missing
    LimiterSeen = 16,       // the limiter's wait has a scope of its own (engine_frame)
    PresentsItself = 32,    // no render thread: the game thread presents
    Slow = 64,              // has a SlowFrame block
    QueueKnown = 128,       // queue_frame counts: our material system draws
    WaitsKnown = 256        // with NoStages: the two waits are measured all the same, and unnamed is the rest of the frame
};
enum Cell : size_t
{
    Number, End, Flags, Frame,
    FirstStage, LastStage = FirstStage + StageCount - 1,
    Scopes, LuaCalls, ModelsDrawn, PropDraws, ParticleDraws, BoneSetups,
    GcStep, GcFull, GcMark, GcSweep, GcFinalize, LuaBytes,
    FileOps, FileBytes, FileTime,
    NetIn, NetOut, EntityPackets, EntityUpdates,
    QueueFrame, Own,
    Cells
};
}
inline Column FrameColumn(size_t cell)
{
    if (cell >= frame::FirstStage && cell <= frame::LastStage) return { NameOf(Stage(cell - frame::FirstStage)), Unit::Time };
    static const Column before[] = { { "number", Unit::Count }, { "end", Unit::Moment }, { "flags", Unit::Flags }, { "frame", Unit::Time } };
    static const Column after[] = {
        { "scopes", Unit::Count }, { "lua_calls", Unit::Count }, { "models_drawn", Unit::Count }, { "prop_draws", Unit::Count },
        { "particle_draws", Unit::Count }, { "bone_setups", Unit::Count },
        { "gc_step", Unit::Time }, { "gc_full", Unit::Time }, { "gc_mark", Unit::Time }, { "gc_sweep", Unit::Time }, { "gc_finalize", Unit::Time },
        { "lua_bytes", Unit::Bytes }, { "file_ops", Unit::Count }, { "file_bytes", Unit::Bytes }, { "file_time", Unit::Time },
        { "net_in", Unit::Bytes }, { "net_out", Unit::Bytes }, { "entity_packets", Unit::Count }, { "entity_updates", Unit::Count },
        { "queue_frame", Unit::Count }, { "own", Unit::Time } };
    static_assert(sizeof before / sizeof *before == frame::FirstStage && sizeof after / sizeof *after == frame::Cells - frame::Scopes);
    return cell < frame::FirstStage ? before[cell] : after[cell - frame::Scopes];
}

// ---- one row per Present (render/frame_records.h)
namespace present
{
enum Cell : size_t
{
    End, QueueFrame, Number, GpuPresent, Gpu, Wall, Starved, SlotWait, GpuWait, SwapWait, SwapCall,
    Draw, Commit, Pass, Textures, Record, Pipelines, PresentTime,
    Draws, DrawCalls, Passes, Skipped, Waiting, PipelinesMade, ShadersCompiled, ShadersLoaded, Uploads, UploadBytes, ConstantBytes, Submits,
    Own, Threaded,
    Generated, GenerationGpu,
    Cells
};
}
inline Column PresentColumn(size_t cell)
{
    static const Column columns[] = {
        { "end", Unit::Moment }, { "queue_frame", Unit::Count }, { "number", Unit::Count }, { "gpu_present", Unit::Count }, { "gpu", Unit::Time },
        { "wall", Unit::Time }, { "starved", Unit::Time }, { "slot_wait", Unit::Time }, { "gpu_wait", Unit::Time }, { "swap_wait", Unit::Time },
        { "swap_call", Unit::Time }, { "draw", Unit::Time }, { "commit", Unit::Time }, { "pass", Unit::Time }, { "textures", Unit::Time },
        { "record", Unit::Time }, { "pipelines", Unit::Time }, { "present", Unit::Time }, { "draws", Unit::Count }, { "draw_calls", Unit::Count },
        { "passes", Unit::Count }, { "skipped", Unit::Count }, { "waiting", Unit::Count }, { "pipelines_made", Unit::Count },
        { "shaders_compiled", Unit::Count }, { "shaders_loaded", Unit::Count }, { "uploads", Unit::Count }, { "upload_bytes", Unit::Bytes },
        { "constant_bytes", Unit::Bytes }, { "submits", Unit::Count }, { "own", Unit::Time }, { "threaded", Unit::Flags },
        // pictures generated after this frame of the game, and the graphics card's time for them, which "gpu" does not have in it
        { "generated", Unit::Count }, { "generation_gpu", Unit::Time } };
    static_assert(sizeof columns / sizeof *columns == present::Cells);
    return columns[cell];
}

// ---- one row per second
namespace second
{
enum Cell : size_t
{
    Time, TickRate, Ping, Players, MaxPlayers, Entities, Npcs, Props, X, Y, Z, LuaHeapKb,
    FramesLost, PresentsLost, StackSamples, Suspended, WorkerTime, Snapshot,
    GameStops, GameStopped, GameLongestStop,
    Cells
};
}
inline Column SecondColumn(size_t cell)
{
    static const Column columns[] = {
        { "time", Unit::Moment }, { "tick_rate", Unit::Count }, { "ping_ms", Unit::Count }, { "players", Unit::Count }, { "max_players", Unit::Count },
        { "entities", Unit::Count }, { "npcs", Unit::Count }, { "props", Unit::Count },
        { "x256", Unit::Signed }, { "y256", Unit::Signed }, { "z256", Unit::Signed },      // the player's place in steps of 256 units
        { "lua_heap_kb", Unit::Count }, { "frames_lost", Unit::Count }, { "presents_lost", Unit::Count },       // since the row before
        // "suspended" is the sampler's own time on its stacks, of all threads and with the unwinding: what the stacks cost the
        // game thread are the three columns of its stops, measured from before each suspend until after the resume
        { "stack_samples", Unit::Count }, { "suspended", Unit::Time }, { "worker_time", Unit::Time }, { "lua_snapshot", Unit::Time },
        { "game_stops", Unit::Count }, { "game_stopped", Unit::Time }, { "game_longest_stop", Unit::Time } };
    static_assert(sizeof columns / sizeof *columns == second::Cells);
    return columns[cell];
}
constexpr int PlaceStep = 256;

// ---- a slow frame
#pragma pack(push, 1)
struct SlowFrameHeader
{
    uint32_t number;
    uint32_t frame;             // time
    uint32_t suspended;         // the sampler's own time on the frame's stacks, of all threads, the unwinding included
    uint8_t whole;              // among the worst so far: nothing is left out but what is under a thousandth of the frame
    uint16_t scopes;            // ScopeCells each, parents first
    uint16_t threads;           // ThreadCells each, followed by its stacks as {u32 stack, u16 samples}
    uint16_t luaRows;           // {u32 row, LuaCells} each
};
struct ScopeCells
{
    int16_t parent;             // place in this list, -1: the frame itself
    uint8_t stage;
    uint32_t name;
    uint32_t calls;
    uint32_t time;              // with the scopes inside
};
struct ThreadCells
{
    uint8_t kind;               // ThreadKind
    uint16_t samples;
    uint16_t stacks;
};
struct LuaCells
{
    uint32_t calls, inclusive, exclusive, worst, interpreted, samples, bytes;
};
struct GameThreadCells
{
    uint32_t number;            // the slow frame's
    uint32_t stops;             // by the sampler
    uint32_t stopped, longest;  // time: all its stops, and the longest
    uint32_t watched, ran;      // time: from the thread's first stack in the frame to its last, and the processor time it had of it
};
#pragma pack(pop)
enum class ThreadKind : uint8_t { Game, Render, DrawWorker, Count };
}
