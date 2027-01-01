// Offline test of propambient.h against the installed engine.dll.
//
// The engine's own ambient sampling (1E04C0) runs on a fake world: R_LightVec's entry is redirected to a
// deterministic ray (a colour and a surface from the end point, a fixed amount of work, the trace counter raised as
// the engine does), the world brush, the sky light, the materials' reflectivity and studiorender's cube directions
// are fakes in the engine's globals. The same origins then go through the patched entry while the loading byte is
// up (rays on pool threads) and while it is down (the engine's path): every cube must be bitwise the engine's own,
// the trace counter must end where the serial calls leave it, and the batch must have used other threads.
// The leaf step (EA4C0) runs unpatched and patched on the same leaves sharing displacements: the trace's list must
// come out the same, and the patched step must leave the surface marks alone.
// Also: the patched and relied-on functions have no relocated bytes (loaded bytes equal the file's), and removal
// restores every byte.
#include "propambient.h"
#include "engine/testteam.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <set>
#include <mutex>
#include <vector>

namespace
{
const wchar_t* const GameBin = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
const wchar_t* const EnginePath = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64\\engine.dll";
constexpr size_t RvaWorldBrush = 0x8ABBC8, RvaStudioRender = 0xDBD200;

int g_failures;
void Check(bool ok, const char* what)
{
    if (!ok) { std::printf("  FAIL: %s\n", what); g_failures++; }
}

unsigned char* g_en;

// ---- the fake world ---------------------------------------------------------------------------------------------

struct FakeMaterial
{
    void** vtable;
    float reflectivity[3];
};
void FakeReflectivity(FakeMaterial* m, float* out) { memcpy(out, m->reflectivity, sizeof m->reflectivity); }

void* g_materialVtable[40];
FakeMaterial g_materials[4];
alignas(16) unsigned char g_texinfo[4 * 0x58];
alignas(16) unsigned char g_lights[3 * 0x58];
alignas(16) unsigned char g_world[0x200];
alignas(16) unsigned char g_surfaces[4][0x28];

// IStudioRender's ambient directions (slots 0x70 count, 0x78 array)
float g_boxDirs[6][3] = { { 0.8f, 0.6f, 0.0f }, { -0.8f, -0.6f, 0.0f }, { 0.0f, 0.6f, 0.8f }, { 0.0f, -0.6f, -0.8f }, { 0.6f, 0.0f, 0.8f }, { -0.6f, 0.0f, -0.8f } };
int FakeBoxCount(void*) { return 6; }
const float* FakeBoxDirs(void*) { return &g_boxDirs[0][0]; }
void* g_studioVtable[20];
void** g_studio = g_studioVtable;

std::mutex g_threadsLock;
std::set<DWORD> g_threads;
int g_rayWork = 400;
bool g_noteThreads = true;      // off while timing: the lock would hold the threads up

// R_LightVec's stand-in: deterministic in the end point, about a microsecond of work.
void* FakeLightVec(const float* start, const float* end, uint64_t, float* color, void*, void*, void*, void*)
{
    propambient::At<int>(g_en, propambient::RvaTraceCounter)++;
    if (g_noteThreads)
    {
        std::lock_guard<std::mutex> lock(g_threadsLock);
        g_threads.insert(GetCurrentThreadId());
    }
    float x = end[0] - start[0], y = end[1] - start[1], z = end[2] - start[2];
    volatile float sink = 0.0f;
    for (int i = 0; i < g_rayWork; i++) sink = sink * 0.5f + x * 1e-6f;
    color[0] = std::fabs(x) * 1e-5f + 0.25f;
    color[1] = std::fabs(y) * 2e-5f + 0.125f;
    color[2] = std::fabs(z) * 3e-5f + sink * 0.0f;
    uint32_t bits[3];
    memcpy(bits, end, sizeof bits);
    const uint32_t h = (bits[0] ^ (bits[1] * 31u) ^ (bits[2] * 131u)) * 2654435761u;
    switch ((h >> 8) % 5)
    {
        case 0: return nullptr;
        case 1: return g_surfaces[0];                       // sky
        default: return g_surfaces[1 + (h >> 16) % 3];      // textured
    }
}

void BuildWorld()
{
    g_materialVtable[0xF8 / 8] = reinterpret_cast<void*>(&FakeReflectivity);
    for (int i = 0; i < 4; i++)
    {
        g_materials[i] = { g_materialVtable, { 0.2f + 0.1f * i, 0.5f - 0.05f * i, 0.33f + 0.07f * i } };
        *reinterpret_cast<FakeMaterial**>(g_texinfo + i * 0x58 + 0x50) = &g_materials[i];
    }
    *reinterpret_cast<uint32_t*>(g_surfaces[0]) = 4;                       // SURFDRAW_SKY
    for (int i = 1; i < 4; i++) *reinterpret_cast<uint16_t*>(g_surfaces[i] + 0x1A) = static_cast<uint16_t>((i - 1) * 2 + 1);
    *reinterpret_cast<int*>(g_lights + 0 * 0x58 + 0x28) = 1;
    *reinterpret_cast<int*>(g_lights + 1 * 0x58 + 0x28) = 5;              // emit_skyambient
    const float sky[3] = { 0.7f, 0.8f, 1.3f };
    memcpy(g_lights + 1 * 0x58 + 0xC, sky, sizeof sky);
    *reinterpret_cast<int*>(g_world + 0xA8) = 4;
    *reinterpret_cast<unsigned char**>(g_world + 0xB0) = g_texinfo;
    *reinterpret_cast<int*>(g_world + 0x128) = 3;
    *reinterpret_cast<unsigned char**>(g_world + 0x130) = g_lights;
    g_studioVtable[0x70 / 8] = reinterpret_cast<void*>(&FakeBoxCount);
    g_studioVtable[0x78 / 8] = reinterpret_cast<void*>(&FakeBoxDirs);
}

// ---- engine globals and code, saved and put back --------------------------------------------------------------------

struct Saved
{
    unsigned char* at;
    std::vector<unsigned char> bytes;
};
std::vector<Saved> g_saved;

void Poke(unsigned char* at, const void* bytes, size_t n)
{
    g_saved.push_back({ at, std::vector<unsigned char>(at, at + n) });
    DWORD old;
    VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old);
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
}

void RestoreAll()
{
    for (auto it = g_saved.rbegin(); it != g_saved.rend(); ++it) propambient::Write(it->at, it->bytes.data(), it->bytes.size());
    g_saved.clear();
}

unsigned char* AllocNear(unsigned char* base, size_t size)
{
    for (uintptr_t at = (reinterpret_cast<uintptr_t>(base) - 0x10000000) & ~uintptr_t(0xFFFF); at < reinterpret_cast<uintptr_t>(base); at += 0x10000)
        if (void* p = VirtualAlloc(reinterpret_cast<void*>(at), size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) return static_cast<unsigned char*>(p);
    return nullptr;
}

// Loaded bytes equal to the file's: nothing in the range is relocated, so a hash of the loaded code is the build's.
bool SameAsFile(const unsigned char* loaded, size_t rva, size_t n)
{
    HANDLE f = CreateFileW(EnginePath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(loaded);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(loaded + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    long offset = -1;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (rva >= sec[i].VirtualAddress && rva + n <= sec[i].VirtualAddress + sec[i].SizeOfRawData)
            offset = static_cast<long>(rva - sec[i].VirtualAddress + sec[i].PointerToRawData);
    std::vector<unsigned char> buf(n);
    DWORD got = 0;
    const bool read = offset >= 0 && SetFilePointer(f, offset, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER && ReadFile(f, buf.data(), static_cast<DWORD>(n), &got, nullptr) && got == n;
    CloseHandle(f);
    return read && !memcmp(buf.data(), loaded + rva, n);
}

bool LoadSitesOriginal()
{
    return !memcmp(g_en + propambient::RvaRayCall, propambient::RayCall, sizeof propambient::RayCall) &&
           !memcmp(g_en + propambient::RvaLeafMark, propambient::LeafMark, sizeof propambient::LeafMark);
}

bool PatchSitesOriginal()
{
    return !memcmp(g_en + propambient::RvaAmbient, propambient::AmbientEntry, sizeof propambient::AmbientEntry) &&
           !memcmp(g_en + propambient::RvaRayCall, propambient::RayCall, sizeof propambient::RayCall) &&
           !memcmp(g_en + propambient::RvaLeafMark, propambient::LeafMark, sizeof propambient::LeafMark);
}

double Seconds(LARGE_INTEGER a, LARGE_INTEGER b)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return double(b.QuadPart - a.QuadPart) / double(f.QuadPart);
}

// ---- the leaf step --------------------------------------------------------------------------------------------------

alignas(16) unsigned char g_disps[5 * 0x308];
alignas(16) unsigned char g_dispSurfaces[5][0x28];
void* FakeParent(unsigned char* disp) { return *reinterpret_cast<void**>(disp + 0x1F0); }
void* g_dispVtable[20];
struct DispArray { void* unused; unsigned char* base; } g_dispArray = { nullptr, g_disps };
uint16_t g_dispIndices[16];

using LeafFn = void* (*)(void* node, float from, float to, void* color, void* trace);

// Runs the leaf step over leaves given as lists of displacement numbers; returns the trace's list.
std::vector<void*> RunLeaves(const std::vector<std::vector<uint16_t>>& leaves)
{
    alignas(16) unsigned char trace[0x100] = {};
    alignas(16) unsigned char node[0x60] = {};
    float color[3] = {};
    const auto leaf = reinterpret_cast<LeafFn>(g_en + propambient::RvaLeaf);
    for (const auto& disps : leaves)
    {
        memcpy(g_dispIndices, disps.data(), disps.size() * sizeof(uint16_t));
        *reinterpret_cast<uint16_t*>(node + 0x4C) = 0;
        *reinterpret_cast<uint16_t*>(node + 0x4E) = static_cast<uint16_t>(disps.size());
        leaf(node, 0.0f, 1.0f, color, trace);
    }
    const char* list = reinterpret_cast<const char*>(trace + 0x88);
    return std::vector<void*>(propambient::ListElements(list), propambient::ListElements(list) + propambient::ListCount(list));
}

void TestLeaf()
{
    g_dispVtable[5] = reinterpret_cast<void*>(&FakeParent);
    for (int i = 0; i < 5; i++)
    {
        *reinterpret_cast<void***>(g_disps + i * 0x308) = g_dispVtable;
        *reinterpret_cast<void**>(g_disps + i * 0x308 + 0x1F0) = g_dispSurfaces[i];
    }
    *reinterpret_cast<DispArray**>(g_world + 0xD0) = &g_dispArray;
    *reinterpret_cast<uint16_t**>(g_world + 0x1B0) = g_dispIndices;
    const std::vector<std::vector<uint16_t>> leaves = { { 0, 1, 2 }, { 1, 3 }, { 0, 1, 2 }, { 4, 0 }, { 3 } };

    int& counter = propambient::At<int>(g_en, propambient::RvaTraceCounter);
    auto resetMarks = [] { for (auto& s : g_dispSurfaces) *reinterpret_cast<int*>(s + 0x24) = 41; };
    resetMarks();
    counter = 42;
    const std::vector<void*> want = RunLeaves(leaves);
    Check(want.size() == 5, "the engine's leaf step lists each displacement once");

    unsigned char* stubs = AllocNear(g_en, propambient::StubSize);
    Check(stubs && propambient::HookSite(g_en, stubs) && propambient::WriteSites(), "hook and load sites go in");
    resetMarks();
    counter = 42;
    const std::vector<void*> got = RunLeaves(leaves);
    Check(got == want, "the patched leaf step lists the same displacements in the same order");
    bool marksKept = true;
    for (auto& s : g_dispSurfaces) marksKept &= *reinterpret_cast<int*>(s + 0x24) == 41;
    Check(marksKept, "the patched leaf step leaves the surface marks alone");
    Check(!propambient::Unhook(g_en), "removal");
}

// ---- the ambient sampling -------------------------------------------------------------------------------------------

struct Cube { float face[6][3]; };

std::vector<Cube> RunAmbient(const std::vector<std::array<float, 3>>& origins)
{
    std::vector<Cube> cubes(origins.size());
    const auto ambient = reinterpret_cast<propambient::AmbientFn>(g_en + propambient::RvaAmbient);
    for (size_t i = 0; i < origins.size(); i++) ambient(origins[i].data(), &cubes[i].face[0][0]);
    return cubes;
}

bool SameCubes(const std::vector<Cube>& a, const std::vector<Cube>& b)
{
    return a.size() == b.size() && !memcmp(a.data(), b.data(), a.size() * sizeof(Cube));
}

void TestAmbient()
{
    unsigned char* en = g_en;
    // The count is r_lightcache_numambientsamples (1 to 162, default 162), copied when the light cache is set up
    // (1E4EE0); the directions are a static table.
    const int samples = 162;
    Poke(en + propambient::RvaSampleCount, &samples, sizeof samples);
    const float* dirs = reinterpret_cast<const float*>(en + propambient::RvaSampleDirs);
    float lengthSquared = dirs[0] * dirs[0] + dirs[1] * dirs[1] + dirs[2] * dirs[2];
    std::printf("  sample directions: %d, first (%.4f %.4f %.4f), ray length %.2f\n", samples, dirs[0], dirs[1], dirs[2], propambient::At<float>(en, propambient::RvaRayLength));
    Check(std::fabs(lengthSquared - 1.0f) < 1e-3f, "the sample directions are a static table of unit vectors");

    std::vector<std::array<float, 3>> origins;
    for (int i = 0; i < 300; i++) origins.push_back({ -3000.0f + i * 17.25f, 512.5f - i * 3.0f, 64.0f + (i % 7) * 33.3f });

    int& counter = propambient::At<int>(en, propambient::RvaTraceCounter);
    unsigned char& loading = propambient::At<unsigned char>(en, propambient::RvaLoading);
    counter = 1000;
    g_threads.clear();
    LARGE_INTEGER t0, t1, t2, t3;
    QueryPerformanceCounter(&t0);
    const std::vector<Cube> want = RunAmbient(origins);
    QueryPerformanceCounter(&t1);
    const int wantCounter = counter;
    Check(wantCounter == 1000 + samples * static_cast<int>(origins.size()), "the stand-in ray raises the trace counter once per ray");

    unsigned char* stubs = AllocNear(en, propambient::StubSize);
    Check(stubs && propambient::HookSite(en, stubs), "hook goes in");
    Check(propambient::CheckSite(en) != nullptr, "a patched engine is not patched again");

    loading = 0;
    counter = 1000;
    g_threads.clear();
    const std::vector<Cube> outside = RunAmbient(origins);
    Check(SameCubes(outside, want) && counter == wantCounter && g_threads.size() == 1, "outside a load the engine's own path runs, same cubes");
    Check(!propambient::g_loadSites && LoadSitesOriginal(), "outside a load the leaf step and the ray call are the engine's");

    loading = 1;
    counter = 1000;
    g_threads.clear();
    propambient::g_missedRays = 0;
    QueryPerformanceCounter(&t2);
    const std::vector<Cube> batched = RunAmbient(origins);
    QueryPerformanceCounter(&t3);
    loading = 0;
    Check(SameCubes(batched, want), "batched cubes are bitwise the engine's own");
    Check(counter == wantCounter, "the trace counter ends where the serial calls leave it");
    Check(propambient::g_missedRays == 0, "every ray of the engine's loop was answered from the batch");
    Check(g_threads.size() > 1, "rays ran on more than one thread");
    Check(propambient::g_loadSites && !LoadSitesOriginal(), "the load wrote the leaf step and the ray call");
    Check(!propambient::EndLoad() && LoadSitesOriginal() && !PatchSitesOriginal(), "the load's end restores them, the entry stays");
    std::printf("  %zu origins x %d rays: engine %.1f ms, batched %.1f ms on %zu threads (%.1fx)\n", origins.size(), samples,
                Seconds(t0, t1) * 1e3, Seconds(t2, t3) * 1e3, g_threads.size(), Seconds(t0, t1) / Seconds(t2, t3));

    // In the game with the frame helpers: the same batches, and the sites stay written when a load ends.
    propambient::g_team = testteam::Start();
    counter = 1000;
    g_threads.clear();
    propambient::g_missedRays = 0;
    const std::vector<Cube> inGame = RunAmbient(origins);
    Check(SameCubes(inGame, want) && counter == wantCounter && propambient::g_missedRays == 0, "cubes made in the game are the engine's own");
    Check(g_threads.size() > 1, "the frame helpers trace rays");
    Check(!propambient::g_loadSites && !LoadSitesOriginal(), "the sites are written without a load");
    g_noteThreads = false;
    Cube cube;
    LARGE_INTEGER t4, t5, t6;
    QueryPerformanceCounter(&t4);
    RunAmbient(origins);
    QueryPerformanceCounter(&t5);
    for (size_t i = 0; i < origins.size(); i++) propambient::g_orig(origins[i].data(), &cube.face[0][0]);
    QueryPerformanceCounter(&t6);
    g_noteThreads = true;
    std::printf("  in the game: engine %.1f ms, with the frame helpers %.1f ms (%.1fx)\n", Seconds(t5, t6) * 1e3, Seconds(t4, t5) * 1e3, Seconds(t5, t6) / Seconds(t4, t5));
    loading = 1;
    Check(SameCubes(RunAmbient(origins), want), "a load with the frame helpers gives the same cubes");
    loading = 0;
    Check(!propambient::EndLoad() && !LoadSitesOriginal(), "the sites stay after it");
    propambient::g_team = nullptr;
    Check(!propambient::RestoreSites() && LoadSitesOriginal(), "without the helpers they are put back");

    // The light-trace debug convar on: the engine's path, since its debug lines are not drawn from other threads.
    alignas(16) static unsigned char debugCvar[0x80] = {};
    *reinterpret_cast<int*>(debugCvar + 0x58) = 1;
    unsigned char* cvarAt = debugCvar;
    Poke(en + propambient::RvaTraceDebugCvar, &cvarAt, sizeof cvarAt);
    loading = 1;
    Check(!propambient::BatchAllowed(en), "no batch while the light-trace debug convar is on");
    loading = 0;

    // A second load writes the sites again and gives the same cubes.
    *reinterpret_cast<int*>(debugCvar + 0x58) = 0;
    loading = 1;
    counter = 1000;
    const uint64_t batchesBefore = propambient::g_batches.load();
    Check(SameCubes(RunAmbient(origins), want), "a second load gives the same cubes");
    Check(propambient::g_loadSites && propambient::g_batches.load() > batchesBefore, "a second load writes the sites and batches again");
    loading = 0;
    Check(!propambient::Unhook(en) && PatchSitesOriginal(), "removal restores the original bytes");

    // An entry another module rewrote after us is left as it is.
    Check(propambient::HookSite(en, stubs), "hook goes in again");
    const unsigned char foreign[5] = { 0xE9, 0x11, 0x22, 0x33, 0x44 };
    propambient::Write(en + propambient::RvaAmbient, foreign, sizeof foreign);
    Check(propambient::Unhook(en) != nullptr && !memcmp(en + propambient::RvaAmbient, foreign, sizeof foreign), "a foreign jump at the entry is left and reported");
    propambient::Write(en + propambient::RvaAmbient, propambient::AmbientEntry, 5);
}
}

int main()
{
    SetDllDirectoryW(GameBin);
    g_en = reinterpret_cast<unsigned char*>(LoadLibraryW(EnginePath));
    SetDllDirectoryW(nullptr);
    if (!g_en) { std::printf("propambient: engine.dll not loaded\nFAILED\n"); return 1; }

    using propambient::Fnv;
    std::printf("hashes: ambient %016llx, R_LightVec %016llx, leaf %016llx, samples %016llx\n",
                static_cast<unsigned long long>(Fnv(g_en + propambient::RvaAmbient, propambient::AmbientLen)),
                static_cast<unsigned long long>(Fnv(g_en + propambient::RvaLightVec, propambient::LightVecLen)),
                static_cast<unsigned long long>(Fnv(g_en + propambient::RvaLeaf, propambient::LeafLen)),
                static_cast<unsigned long long>(Fnv(g_en + propambient::RvaNoSamples, propambient::NoSamplesLen)));
    Check(SameAsFile(g_en, propambient::RvaAmbient, propambient::AmbientLen) && SameAsFile(g_en, propambient::RvaLightVec, propambient::LightVecLen) &&
              SameAsFile(g_en, propambient::RvaLeaf, propambient::LeafLen) && SameAsFile(g_en, propambient::RvaNoSamples, propambient::NoSamplesLen),
          "the checked functions hold no relocated bytes");
    const char* why = propambient::CheckSite(g_en);
    Check(!why, why ? why : "");
    Check(PatchSitesOriginal(), "the patched bytes are the known ones");
    if (g_failures) { std::printf("FAILED (%d)\n", g_failures); return 1; }

    BuildWorld();
    unsigned char* world = g_world;
    void** studio = reinterpret_cast<void**>(&g_studio);
    alignas(16) static unsigned char quietCvar[0x80] = {};
    unsigned char* quiet = quietCvar;
    Poke(g_en + RvaWorldBrush, &world, sizeof world);
    Poke(g_en + RvaStudioRender, &studio, sizeof studio);
    Poke(g_en + propambient::RvaTraceDebugCvar, &quiet, sizeof quiet);
    unsigned char jump[14];
    propambient::AbsoluteJump(jump, reinterpret_cast<const void*>(&FakeLightVec));
    Poke(g_en + propambient::RvaLightVec, jump, sizeof jump);

    TestAmbient();
    RestoreAll();
    Poke(g_en + RvaWorldBrush, &world, sizeof world);
    TestLeaf();
    RestoreAll();

    std::printf(g_failures ? "FAILED (%d)\n" : "propambient: PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
