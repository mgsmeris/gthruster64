// The shader API's side of parallel draw recording (docs/parallel-draw-recording.md), for the material system's run executor
// (matsys/parallel_draws.h). Defined in shaderapi12.cpp.
//
// A run: the render thread begins it, loads each recorder with the API's state at the start of the recorder's slice while it replays
// the run's state commands itself (its draws dropped), and ends it. Each worker enters its recorder, executes its slice and leaves.
// A hazard on any thread cuts the run at that thread's slice (run_cut.h): the slices before it are kept, and the render thread draws
// on from the start of the first one that is not.
#pragma once
#include "run_cut.h"

class IShaderAPI;
class IShaderUtil;
struct Sa12Recorder;

// A worker's recorder; `util` is the shader utility of the worker's context (its API binds standard textures through it).
extern "C" Sa12Recorder* Sa12CreateRecorder(IShaderUtil* util);
extern "C" void Sa12DestroyRecorder(Sa12Recorder* recorder);
// The recorder's API: the worker's context and shader DLL copy draw through it.
extern "C" IShaderAPI* Sa12RecorderApi(Sa12Recorder* recorder);

// Render thread, outside a run: the scene's draws have begun and the passes over it come with the next draw of the interface. A run
// whose first slice holds that draw keeps nothing, so the executor has the render thread take the commands through the run's first
// draw before it begins the run.
extern "C" bool Sa12SceneEndPending();
// Render thread. Takes the API's lock until Sa12RunEnd, keeps the API's state to go back to, sets up the targets and makes the
// textures the workers may read readable. False: no run; the caller draws the commands itself.
extern "C" bool Sa12RunBegin(Sa12Recorder* const* recorders, int count, RunCut* cut);
// Render thread, inside a run: while on, its draws are dropped and whatever would change shared state is a hazard.
extern "C" void Sa12RunReplay(bool on);
extern "C" const char* Sa12RunReplayHazard();
// Render thread, inside a run: the recorder starts from the API's state as it is now, the start of the recorder's slice.
extern "C" void Sa12RecorderLoad(Sa12Recorder* recorder);
// The worker's thread draws through the recorder until it leaves; Leave returns the first hazard on that thread, null for none.
extern "C" void Sa12RecorderEnter(Sa12Recorder* recorder);
extern "C" const char* Sa12RecorderLeave(Sa12Recorder* recorder);
// Render thread, once every worker has left: how many of the first `count` recorders' slices can be kept. Fewer when an interface draw
// of a slice ended the scene an earlier one drew: the passes over the finished scene run between them.
extern "C" int Sa12RunKeepable(Sa12Recorder* const* recorders, int count);
// Render thread, inside a run whose last slices are not kept: the API's state is the run's start again.
extern "C" void Sa12RunRewind();
// Render thread: ends the run. The lists of the first `keep` recorders go to the GPU after what the frame recorded before the run, in
// order, and the API's state is where the last of them ended.
extern "C" void Sa12RunEnd(Sa12Recorder* const* recorders, int count, int keep);
