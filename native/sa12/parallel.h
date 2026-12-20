// Parallel draw recording (docs/parallel-draw-recording.md): what a thread taking part in a run of draws is to the shader API.
//
// During a run the render thread replays the run's state commands (its draws are dropped) while worker threads record the run's
// slices into lists of their own. Shared objects (textures, meshes, pipeline caches, the frame's list) are read, never changed:
// whatever would change one is a hazard. A hazard stops the whole run, its lists are dropped and the render thread draws the
// run itself, as without workers. Included by shaderapi12.cpp before the headers that check it.
#pragma once
#include <atomic>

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
};

struct RunThread
{
    std::atomic<bool>* abort = nullptr;     // the run's: set by the first hazard on any thread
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
    r.abort->store(true, std::memory_order_relaxed);
    return true;
}
inline bool InRun() { return t_run != nullptr; }

}   // namespace sa12
