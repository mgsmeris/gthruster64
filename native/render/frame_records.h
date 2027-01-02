// What g64render.dll records of every frame it presents, for the session recorder (session/recorder.h).
//
// The thread that presents writes one record per Present into a ring; the recorder's worker takes them out through
// G64RenderTakeFrames. Nothing is recorded before G64RenderRecordFrames(true) and nothing blocks: a full ring drops the record and
// counts it. All times are of the presenting thread, from the end of the Present before to the end of this one.
#pragma once
#include <cstdint>

// The parts of a frame on the game thread that belong to the renderer.
enum class G64GamePart : uint32_t { RenderWait, BeginFrame, EndFrame, Swap, Count };

// Totals the shader API keeps on the presenting thread, in ProfNow ticks (sa12/proftime.h) where they are times.
struct G64PresentTotals {
    uint64_t draw, commit, pass, textures, record, pipelines, present;   // the draw path's stages (Renderer::Prof)
    uint64_t gpuWait;        // on a fence: the GPU has not finished an earlier frame
    uint64_t swapWait;       // on the swap chain's frame latency object: the frames before are not shown yet
    uint64_t swapCall;       // inside IDXGISwapChain::Present
    uint64_t gpu;            // GPU timestamp ticks of all frames timed so far
    uint64_t gpuFrames, gpuFrequency;
    uint64_t presents;       // this one included
    uint64_t draws, drawCalls, passes, skipped, waiting;
    uint64_t pipelinesMade, shadersCompiled, shadersLoaded;
    uint64_t uploads, uploadBytes, constantBytes, submits;
    uint64_t generated;      // pictures generated and handed to the screen between the game's own (sa12/frame_generation_api.h)
    uint64_t generationGpu;  // GPU timestamp ticks of making them; the swap chain's own copies are not in it
};

struct G64PresentRecord {
    static constexpr uint64_t NoQueueFrame = ~0ull;

    uint64_t end;            // __rdtsc at the end of Present
    uint64_t queueFrame;     // the frame of our render queue it presented, counted from 0; NoQueueFrame: another material system draws
    uint64_t present;        // its number, from 1
    uint64_t gpuPresent;     // the Present whose GPU time became known in this one; 0: none
    uint32_t gpuNs;
    uint32_t wallNs;         // from the end of the Present before; 0 for the first
    uint32_t starvedNs;      // the thread had nothing to draw: it waited for the game thread
    uint32_t slotWaitNs;     // it waited for models the game thread still fills in
    uint32_t gpuWaitNs, swapWaitNs, swapCallNs;
    uint32_t drawNs, commitNs, passNs, texturesNs, recordNs, pipelinesNs, presentNs;
    uint32_t draws, drawCalls, passes, skipped, waiting;
    uint32_t pipelinesMade, shadersCompiled, shadersLoaded;
    uint32_t uploads, uploadBytes, constantBytes, submits;
    uint32_t ownNs;          // making this record
    uint32_t threaded;       // 0: the game thread presents itself
    uint32_t generated;      // pictures generated in this frame: 0 or 1
    uint32_t generationGpuNs; // that became known in this one
};

// GPU time per kind of work (sa12/gpu_passes.h), added up over the frames that were timed in detail.
struct G64GpuPasses {
    static constexpr uint32_t MaxPasses = 32;
    uint32_t count;
    const char* names[MaxPasses];      // literals of g64render.dll
    double ms[MaxPasses];
    uint64_t frames;
};

extern "C" {
// Any one thread. `part` is called on the game thread right before (true) and after (false) each of those parts; a wait can lie inside
// another one.
using G64RenderRecordFramesFn = void (*)(bool on, void (*part)(G64GamePart part, bool begins));
// The recorder's worker. Returns the records written to `out`, oldest first; `dropped`: all that found the ring full so far.
using G64RenderTakeFramesFn = uint32_t (*)(G64PresentRecord* out, uint32_t capacity, uint64_t* dropped);
// The recorder's worker. False while there is nothing newer than the last call.
using G64RenderGpuPassesFn = bool (*)(G64GpuPasses* out);
// Game thread: the frames our render queue has closed so far, and the render thread's id (0: none). False: another material system draws.
using G64RenderClosedFramesFn = bool (*)(uint64_t* closed, unsigned long* renderThread);
}
