// The shader API's side of parallel draw recording (docs/parallel-draw-recording.md), for the material system's run executor
// (matsys/parallel_draws.h). Defined in shaderapi12.cpp.
//
// A run: the render thread begins it, loads each recorder with the API's state at the start of the recorder's slice while it replays
// the run's state commands itself (its draws dropped), and ends it. Each worker enters its recorder, executes its slice and leaves.
// Any hazard on any thread sets the run's abort flag; the run is then dropped and the render thread draws it as without workers.
#pragma once
#include <atomic>

class IShaderAPI;
class IShaderUtil;
struct Sa12Recorder;

// A worker's recorder; `util` is the shader utility of the worker's context (its API binds standard textures through it).
extern "C" Sa12Recorder* Sa12CreateRecorder(IShaderUtil* util);
extern "C" void Sa12DestroyRecorder(Sa12Recorder* recorder);
// The recorder's API: the worker's context and shader DLL copy draw through it.
extern "C" IShaderAPI* Sa12RecorderApi(Sa12Recorder* recorder);

// Render thread. Takes the API's lock until Sa12RunEnd, keeps the API's state to go back to, sets up the targets and makes the
// textures the workers may read readable. False: no run; the caller draws the commands itself.
extern "C" bool Sa12RunBegin(Sa12Recorder* const* recorders, int count, std::atomic<bool>* abort);
// Render thread, inside a run: while on, its draws are dropped and whatever would change shared state is a hazard.
extern "C" void Sa12RunReplay(bool on);
extern "C" const char* Sa12RunReplayHazard();
// Render thread, inside a run: the recorder starts from the API's state as it is now, the start of the recorder's slice.
extern "C" void Sa12RecorderLoad(Sa12Recorder* recorder);
// The worker's thread draws through the recorder until it leaves; Leave returns the first hazard on that thread, null for none.
extern "C" void Sa12RecorderEnter(Sa12Recorder* recorder);
extern "C" const char* Sa12RecorderLeave(Sa12Recorder* recorder);
// Render thread, once every worker has left. keep: the recorders' lists go to the GPU after what the frame recorded before the run,
// in order. Returns whether the run was kept; when not, the API's state is the run's start again.
extern "C" bool Sa12RunEnd(Sa12Recorder* const* recorders, int count, bool keep);
