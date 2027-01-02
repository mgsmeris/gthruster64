// Parallel draw recording (docs/parallel-draw-recording.md): what a thread taking part in a run of draws is to the shader API.
//
// During a run the render thread replays the run's state commands (its draws are dropped) while worker threads record the run's
// slices into lists of their own. Shared objects (textures, meshes, pipeline caches, the frame's list) are read. The ones a draw makes
// or fills on first use (pipelines, layouts, samplers, mesh buffers) a worker makes as the render thread would, one thread at a time
// (HomeWork). Whatever else would change a shared object is a hazard: it cuts the run at the thread's slice (run_cut.h), and the
// render thread draws on from there. Included by shaderapi12.cpp before the headers that check it.
#pragma once
#include <atomic>
#include <mutex>
#include "run_cut.h"

struct ID3D12GraphicsCommandList;
class IShaderUtil;

namespace sa12 {

class Mesh;
class Renderer;
class ShaderApi;

// What a studio draw sets on a shared mesh for one draw (Sa12SetMeshBaseVertex, the colour stream): kept by the thread instead.
struct MeshStreamOverride
{
    const Mesh* mesh = nullptr;
    int baseVertex = 0;
    int vertexIdBase = 0;
    Mesh* colorMesh = nullptr;
    int colorOffset = 0;
};

// The scene boundary as a worker's draws saw it (ShaderApi::TrackSceneBoundary), applied in slice order once the run is kept.
struct SceneEffects
{
    bool sceneDraw = false;             // a scene draw to the back buffer
    bool interfaceFirst = false;        // an interface draw to the back buffer before any scene draw of this slice
    bool hasView = false;               // the last full-depth scene draw's projection and view
    float projection[16] = {};
    float viewProjection[16] = {};
    float viewModelDepth = 0.0f;
    bool hdr = false;
    bool foreignDepth = false;          // depth that is not the world's (ShaderApi::NoteForeignDepth)
    // generated frames (MainView in draw.h): the first view that can be the frame's main one, and whether interface was drawn over
    // the finished scene
    bool hasMainView = false;
    float mainView[16] = {}, mainProjection[16] = {}, mainViewProjection[16] = {};
    bool interfaceOverScene = false;
};

struct RunThread
{
    RunCut* cut = nullptr;                  // the run's: where its hazards end it
    int slice = 0;                          // the slice this thread records, or replays
    const char* hazard = nullptr;           // this thread's first
    bool replay = false;                    // the render thread replaying state: draws are dropped
    ShaderApi* api = nullptr;               // the API this thread draws through
    const Mesh* ownMeshes[2] = {};          // that API's dynamic and flex mesh: the only meshes this thread may change
    Renderer* render = nullptr;             // where its draws are recorded (a worker's)
    IShaderUtil* util = nullptr;            // the material system's utility of this thread's context
    ID3D12GraphicsCommandList* list = nullptr;   // the worker's open list; null while replaying
    MeshStreamOverride streams;
    SceneEffects scene;

    // The list a hazard's caller goes on writing into: never executed.
    ID3D12GraphicsCommandList* DiscardList();
};

inline thread_local RunThread* t_run = nullptr;

// Something the run cannot do on this thread. Returns true so that callers can write `if (InRun() && RunHazard(...)) return;`.
inline bool RunHazard(const char* why)
{
    RunThread& r = *t_run;
    if (!r.hazard) r.hazard = why;
    r.cut->At(r.slice);
    return true;
}
inline bool InRun() { return t_run != nullptr; }

inline std::mutex g_homeLock;
inline thread_local bool t_homeWork = false;

// While it lives, this thread of a run acts as the render thread on the objects the run's threads share: it may make or fill what a
// draw lacks (never replace or free what another thread may be reading), and records on the frame's list, which the GPU runs before
// every list of the run. The render thread holds the API's lock for the whole run, so code under this one takes no ApiLock.
class HomeWork
{
public:
    HomeWork() : lock(g_homeLock), run(t_run) { t_run = nullptr; t_homeWork = true; }
    ~HomeWork() { t_run = run; t_homeWork = false; }
    HomeWork(const HomeWork&) = delete;
    HomeWork& operator=(const HomeWork&) = delete;
private:
    std::lock_guard<std::mutex> lock;
    RunThread* const run;
};

}   // namespace sa12
