// Model, material and texture prefetch from a map's lumps (docs/engine-load.md section 2.6).
//
// The names come from the BSP: the static props' model dictionary (game lump 'sprp'), the material names
// of the texture data string table (lumps 43 and 44), and, once a material's file has been read, the
// textures its text names. Each file is asked for through the file system's AsyncReadMultiple and the bytes
// are thrown away: what the read leaves is the operating system's cache, warm when the engine asks for
// the same file. The engine's own reads are never changed, answered or delayed.
//
// The datacache (B2) and the renderer (A2) take a name instead of the file read, through the two interface structs
// below; the functions that ask them answer false until a module fills them. ConnectRenderer fills the renderer's from
// our material system's G64MaterialSystem001, when that is the material system the game loaded.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>
#include "../core/g64core.h"

namespace prefetch
{
// ---- interfaces of the modules that will take over -----------------------------------------------

// B2, the datacache: starts the read and parse of a model's files on its own workers. `mdlPath` is relative
// ("models/props/x.mdl"). Returns true when it has taken the model (a no-op for a model it has loaded).
struct DatacacheInterface { bool (*prefetchModel)(const char* mdlPath) = nullptr; };
// A2, the renderer: `prefetchMaterial` reads the material's file before it returns, `prefetchTexture` returns at once. Both are called by
// several threads side by side. A mip level of 0 asks for the whole texture.
struct RendererInterface
{
    bool (*prefetchMaterial)(const char* vmtPath) = nullptr;
    bool (*prefetchTexture)(const char* vtfPath, int mipLevel) = nullptr;
};
inline DatacacheInterface g_datacache;
inline RendererInterface g_renderer;

// Finds G64MaterialSystem001 in the loaded materialsystem.dll and fills g_renderer from it (names go to the material system's
// load jobs and the texture library). False, with g_renderer left empty, when the loaded material system is not ours. Call it
// before each prefetch: the material system can be reloaded between maps.
bool ConnectRenderer();

inline bool B2PrefetchModel(const char* mdlPath) { return g_datacache.prefetchModel && g_datacache.prefetchModel(mdlPath); }
inline bool A2PrefetchMaterial(const char* vmtPath) { return g_renderer.prefetchMaterial && g_renderer.prefetchMaterial(vmtPath); }
inline bool A2PrefetchTexture(const char* vtfPath) { return g_renderer.prefetchTexture && g_renderer.prefetchTexture(vtfPath, 0); }

// ---- names from the lumps -------------------------------------------------------------------------

// The model dictionary of the 'sprp' game lump as paths without the extension ("models/props/x"), lower
// case, each once, in the lump's order.
std::vector<std::string> ModelBases(const uint8_t* staticProps, uint32_t size);

// The map's materials as paths ("materials/brick/wall.vmt"), lower case, each once, in the table's order.
// `data` is lump 43 (names, each ended by a zero) and `table` lump 44 (an int offset per entry).
std::vector<std::string> MaterialPaths(const uint8_t* data, uint32_t dataSize, const uint8_t* table, uint32_t tableSize);

// The textures a material file names ($basetexture, $bumpmap and the like) as paths ("materials/x.vtf"),
// lower case, appended to `out` in the order they are found.
void TextureNamesFromVmt(const char* text, size_t size, std::vector<std::string>& out);

// ---- the reads -------------------------------------------------------------------------------------

// Called when a read has finished. `data` and `size` are valid only during the call; `ok` is false for
// a file that does not exist or could not be read.
using ReadDone = void (*)(void* ctx, const uint8_t* data, int size, bool ok);
// Starts an asynchronous read of `path` and returns false when it could not be queued; `done` is then
// not called. May be called from any thread; `done` may run on any thread.
using ReadFn = bool (*)(void* files, const char* path, ReadDone done, void* ctx);

struct Limits
{
    uint32_t window = 24;               // reads in flight
    uint64_t maxBytes = 1536ull << 20;  // all reads of one map together
};

struct Stats
{
    uint32_t issued = 0, missing = 0, taken = 0;   // files asked for, files that were not there, names the A2/B2 modules took
    uint32_t textures = 0;                         // texture files found in material files
    uint64_t bytes = 0;
};

// One map's prefetch: a list of names, issued a window at a time. Each completion issues the next
// read from a job on the core's workers, so nothing blocks and nothing runs on the game thread.
class Prefetcher
{
public:
    Prefetcher(const G64Core& core, void* files, ReadFn read, Limits limits = {}) : core_(core), files_(files), read_(read), limits_(limits) {}
    Prefetcher(const Prefetcher&) = delete;
    Prefetcher& operator=(const Prefetcher&) = delete;

    // Before Start. Materials are asked for first, in the order added, then models.
    void AddMaterials(std::vector<std::string> paths);
    void AddModels(std::vector<std::string> bases);
    // Begins issuing reads.
    void Start();
    // Stops issuing reads; reads in flight finish.
    void Cancel() { cancelled_.store(true, std::memory_order_relaxed); }
    // Waits until no read is in flight and no job of ours runs; false when `ms` have passed (the object must
    // then outlive its reads).
    bool WaitIdle(uint32_t ms);
    Stats Snapshot() const;

private:
    enum class Kind : uint8_t { Material, Model, Texture };
    struct Item { Kind kind; std::string path; };
    struct Request { Prefetcher* owner; Kind kind; std::string path; };

    static constexpr uint32_t MaxPumpJobs = 2;
    static constexpr uint32_t MaxMaterialJobs = 4, MaterialsPerJob = 16;

    static void PumpJob(void* self) { static_cast<Prefetcher*>(self)->Pump(); }
    static void Finished(void* request, const uint8_t* data, int size, bool ok);
    void Pump();
    bool Next(Item& item);
    void Issue(Kind kind, const std::string& path);
    void Read(Kind kind, std::string path);
    // The materials when a renderer takes them: a few jobs hand it the names side by side, each file being read in the call.
    static void MaterialJob(void* self) { static_cast<Prefetcher*>(self)->HandOverMaterials(); }
    void HandOverMaterials();
    void SubmitMaterials() { core_.Submit(&Prefetcher::MaterialJob, this, G64_LOAD, nullptr); }
    void Completed(Request& request, const uint8_t* data, int size, bool ok);
    bool ReservePump();
    void SubmitPump();

    const G64Core& core_;
    void* files_;
    ReadFn read_;
    Limits limits_;
    mutable std::mutex lock_;
    std::condition_variable idle_;
    std::deque<Item> items_, found_;
    std::deque<std::string> materials_;
    std::unordered_set<std::string> seenTextures_;
    uint32_t inFlight_ = 0, jobs_ = 0, pumps_ = 0;      // jobs_: pumps and material jobs
    Stats stats_;
    std::atomic<bool> cancelled_{ false };
};
}
