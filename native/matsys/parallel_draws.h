// Parallel draw recording (docs/parallel-draw-recording.md): the render thread's executor of the queued frame buffers. Runs of state
// and draw commands are split into contiguous slices, each recorded by a worker thread into a D3D12 command list of its own; the
// lists go to the GPU in slice order, so the frame is drawn as the commands were recorded. Every other command runs on the render
// thread between the runs, as without workers.
//
// A worker draws with a context of its own: a shader API that starts from the render thread's state at its slice's start (sa12's
// recorder), a render context and shader utility over it, and its own copies of the shader DLLs. While it records, the render thread
// runs the same commands without their draws, to know the state each later slice starts from and the state after the run. Anything a
// worker would have to change that other threads read (a texture binding, a material's load, a pipeline, a target) is a hazard: the
// run is dropped and the render thread draws it alone. A run that was dropped is tried again some frames later.
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "draw_run.h"
#include "frame_buffer.h"
#include "render_queue.h"

class IShaderAPI;
class IShaderDevice;
class IMaterialSystemHardwareConfig;
struct MaterialSystem_Config_t;
struct Sa12Recorder;

namespace g64ms {

class ImmediateContext;
class LightmapPages;
class Material;
class OcclusionQueries;
class RenderContext;
class ShaderSystem;
class ShaderUtil;
class TextureServices;

struct ParallelDrawsParts {
    IShaderAPI& api;                    // the render thread's
    IShaderDevice& device;
    LightmapPages& lightmaps;
    ShaderUtil& util;                   // the render thread's
    MaterialSystem_Config_t& config;
    TextureServices& textures;
    OcclusionQueries& queries;
    Material* hiddenMaterial;
    IMaterialSystemHardwareConfig* hardware;
    ShaderSystem& shaders;
    SlotWeightFn slotWeight;            // the model draws' slots; null keeps them on the render thread
    RenderContext& context;             // the render thread's: the queue's executor
    std::wstring copiesFolder;          // where the workers' copies of the shader DLLs are written
    int workers = 0;                    // 0: half the logical processors, at most kMaxDrawWorkers; fewer than 2 runs nothing in parallel
    int minSliceDraws = 100;            // a slice's least draws; a run of fewer than two slices' draws stays on the render thread
};

class ParallelDraws final : public BufferExecutor {
public:
    // Null when there are not two workers to run, or they cannot be made (the shader DLL copies): the queue then executes its buffers
    // itself.
    static std::unique_ptr<ParallelDraws> create(const ParallelDrawsParts& parts);
    ~ParallelDraws() override;
    ParallelDraws(const ParallelDraws&) = delete;
    ParallelDraws& operator=(const ParallelDraws&) = delete;

    void execute(const FrameBuffer& buffer, void* executor) override;

    int workers() const { return static_cast<int>(kits_.size()); }
    struct Totals {
        uint64_t workerDraws = 0;       // draws recorded on the workers
        uint64_t renderThreadDraws = 0; // draws the render thread recorded (outside runs, and the runs dropped)
        uint64_t runs = 0;              // runs kept
        uint64_t dropped = 0;           // runs dropped
        const char* lastHazard = nullptr;
    };
    Totals totals() const { return totals_; }

private:
    struct Kit;
    struct SavedState;
    enum class RunResult { NotRun, Kept, Dropped };
    explicit ParallelDraws(const ParallelDrawsParts& parts);

    // The command's weight in a run (its draws), or -1 when it cannot be in one. An unfilled model slot answers -1 unless `wait`.
    int weightOf(const CommandRef& command, bool wait) const;
    void runSerial(size_t begin, size_t end, void* executor);
    // NotRun leaves everything as it was; Dropped puts the render thread's state back. Either way the caller draws the run itself.
    RunResult runParallel(size_t begin, size_t end, uint64_t draws);
    void workerMain(Kit& kit);
    void tally(uint64_t workerDraws, uint64_t renderThreadDraws);

    ParallelDrawsParts parts_;
    std::vector<std::unique_ptr<Kit>> kits_;
    std::unique_ptr<SavedState> saved_;
    std::vector<CommandRef> commands_;      // the buffer being executed; read by the workers during a run
    std::vector<int> weights_;
    // By run ordinal in a buffer. A dropped run is tried again at the next buffer (the render thread has made what it lacked by
    // drawing it), then after waits that double while it keeps being dropped; a kept run starts over.
    struct Backoff {
        uint16_t wait = 0;      // buffers left before the run is tried again
        uint8_t drops = 0;      // dropped in a row
    };
    std::vector<Backoff> backoff_;
    std::atomic<bool> abort_{false};
    std::atomic<bool> stopping_{false};
    DrawRunThread replayThread_{0, &abort_, nullptr};
    Totals totals_;
    struct Window {
        int64_t since = 0;
        uint64_t workerDraws = 0, renderThreadDraws = 0, runs = 0, dropped = 0;
        // The hazards that dropped runs, by reason, in the order first seen.
        static constexpr int kReasons = 6;
        struct Reason {
            const char* why = nullptr;
            uint64_t count = 0;
        } reasons[kReasons];
        uint64_t otherReasons = 0;
    } window_;
    void countHazard(const char* why);
};

}   // namespace g64ms
