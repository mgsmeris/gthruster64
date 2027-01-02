// gThruster64 telemetry: what the in-game module publishes for the overlay and the benchmark
// tool (gthruster64.exe), through named shared memory: no ETW session and no administrator
// rights needed, so it can run with every game start.
//
//   name:  Local\GThruster64Telemetry.<game process id>
//   size:  sizeof(TelemetryBlock), created by the module, opened read-only by readers
//
// Writers: the module only. Rings are single-writer: a record is written first, then its
// counter is incremented (release); a reader reads the counter (acquire), then records with an
// index below it and not older than count - capacity. A record a reader copies may be
// overwritten while it copies: compare the record's sequence number before and after copying,
// and drop it if they differ.
//
// The C# side mirrors these structs exactly (gthruster64\Telemetry.cs); change both together
// and bump Version.
#pragma once
#include <cstdint>

namespace telemetry
{
constexpr uint32_t Magic = 0x34365447;        // "GT64"
constexpr uint32_t Version = 2;
constexpr uint32_t FrameCapacity = 8192;      // about 1-2 minutes of frames
constexpr uint32_t EventCapacity = 2048;

enum Renderer : uint32_t { RendererD3D9 = 0, RendererD3D12 = 1 };
enum Flags : uint32_t { FlagSafeMode = 1, FlagRenderThread = 2, FlagLuaVm = 4 };

// One game frame (the engine's frame on the game thread), plus what the renderer did in it.
// Times in milliseconds. Renderer fields are 0 on the stock D3D9 renderer.
#pragma pack(push, 8)
struct Frame
{
    int64_t seq;                // index of this frame (0, 1, 2...); written last
    int64_t qpcEnd;             // QueryPerformanceCounter at the end of the frame
    float frameMs;              // game frame to game frame
    float gameMs;               // game thread busy in CEngine::Frame
    float renderWaitMs;         // game thread waiting for the render thread (Mat_ThreadedEndframe)
    float drawMs;               // render thread: material draws (shader CPU code + recording)
    float recordMs;             // render thread: recording D3D12 commands (part of drawMs)
    float presentMs;            // render thread: Present
    float gpuWaitMs;            // render thread: waiting for the GPU (frame pacing sync)
    float shaderMs;             // shader translation and compiling finished in this frame
    float pipelineMs;           // pipeline states made in this frame
    uint32_t draws;             // draws made
    uint32_t skipped;           // draws not made (missing combos, errors)
    uint32_t waitingShaders;    // draws skipped while their shader compiles in the background
    uint32_t shadersCompiled;   // shader combos compiled in this frame
    uint32_t shadersFromCache;  // shader combos loaded from the disk cache in this frame
    uint32_t pipelinesMade;     // new pipeline states
    uint32_t constantKB;        // constant data uploaded
    float gcMs;                 // Lua collector steps and full collections in this frame (LuaJIT 2.1 VM; every Lua state on the game thread)
    float gpuMs;                // D3D12: the GPU's time for the latest frame it finished (two or three frames back), first list start
                                // to last list end, idle gaps between its submits left out; 0 when unknown. Was padding before 0.2.80: 0 from older modules
    float renderBusyMs;         // our material system: the render thread's busy time since the last frame (executing commands);
                                // 0 on the stock material system
    uint32_t generated;         // pictures generated since the last frame, which are no frames of the game; was padding before: 0 from older modules
};

enum EventKind : uint32_t
{
    EventShaderCompiled = 1,    // a: static combo, b: dynamic combo, ms: compile time
    EventShaderFromCache = 2,   // a, b as above
    EventShaderPrefetched = 3,  // a, b as above (compiled ahead, during map load)
    EventPipelineMade = 4,      // ms: creation time
    EventHitch = 5,             // ms: frame time; name: the slowest stage
    EventMarker = 6,            // name: text (map loaded, benchmark start/stop...)
};

struct Event
{
    int64_t seq;                // index of this event; written last
    int64_t qpc;
    uint32_t kind;              // EventKind
    float ms;
    int32_t a, b;
    char name[96];              // shader file, stage or marker text, zero-terminated
};

struct Header
{
    uint32_t magic;             // Magic, written last when the block is ready
    uint32_t version;           // Version
    uint32_t frameCapacity, eventCapacity;
    int64_t qpcFrequency;
    uint32_t renderer;          // Renderer
    uint32_t flags;             // Flags
    uint32_t processId;
    uint32_t pad0;
    char moduleVersion[16];     // version.txt of the install
    char gameBuild[32];         // tested build name, or "untested"
    char map[64];               // current map, empty in the menu
    volatile int64_t frameCount;
    volatile int64_t eventCount;
    // live state (overwritten in place)
    volatile int32_t shadersCompiling;   // background compiles running now
    volatile int32_t shadersQueued;      // waiting to compile
    volatile int32_t shadersTotal;       // combos in memory
    volatile int32_t pipelinesTotal;
    char compilingNow[96];               // a shader being compiled now, for the overlay
};

static_assert(sizeof(Frame) == 96 && sizeof(Event) == 128 && sizeof(Header) == 280, "the C# mirror (Telemetry.cs, SelfTest.cs) has these sizes");

struct Block
{
    Header header;
    Frame frames[FrameCapacity];
    Event events[EventCapacity];
};
#pragma pack(pop)

inline void BlockName(wchar_t* out, size_t n, uint32_t pid)
{
    // L"Local\\GThruster64Telemetry.<pid>"
    const wchar_t* p = L"Local\\GThruster64Telemetry.";
    size_t i = 0;
    while (*p && i + 1 < n) out[i++] = *p++;
    wchar_t digits[12]; int d = 0;
    do { digits[d++] = wchar_t(L'0' + pid % 10); pid /= 10; } while (pid && d < 11);
    while (d && i + 1 < n) out[i++] = digits[--d];
    out[i] = 0;
}
}  // namespace telemetry
