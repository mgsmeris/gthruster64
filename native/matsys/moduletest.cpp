// The replacement DLLs beside the game's own, as a player runs them with one of the launcher's switches off: a material system and a
// studio renderer, each ours or the game's, load models of the game's packs while they draw, with and without flexes, decals and
// shadows, and unload them, as the engine does.
// Usage: moduletest <mode> [studio=game|ours] [system=ours|game] [files=test|game|ours] [renderer=ours|game] [models=400]
//             or: moduletest <mode> studio=ours shadows=1 [quality=soft,reversed] [map=1024|2048] [shots=<path>] [cost=1] [moves=1]
//                 [size=640x480] [cache=<folder>]
//   mode      0 no render queue, 1 queued inline, 2 queued threaded
//   renderer  the shader API below the game's material system; ours has its own
//   dump      writes what every chosen material shows Lua to this file and ends; against compares with such a file and ends.
//             With files=game hdr=1 (or 0): first system=game renderer=game dump=x, then system=ours against=x
//   calls     writes which proxies the model draws call to this file; callsagainst compares with such a file (needs the same models=)
//   pictures  writes what the flashlight cases of calls show (the pair system=game renderer=ours, or system=ours studio=game, which has the
//             flexes of faces); picturesagainst compares with it.
//   proppass  1: times what the static prop pass asks for the props among the models, all of them loaded at once, and their draws as
//             entities (model_prepare_test.h); ours only
//   entities  a number of frames: times the draws of the models with bones as the engine makes them (entity_draw_test.h), all loaded at once
//   lists     1: asks for each model's materials before it loads the model, as the engine does for a precached one; the times are printed
//   shadows   only the shadow map of a flashlight on a prop (flashlight_shadow_test.h), with the renderer's options of quality;
//             shots writes its pictures, moves prints what small steps of the light change in them, cost prints only the graphics card's
//             time for a prop that fills the picture
//   size      of the window; the flashlight's filter follows it, so only pictures of one size compare
//   cache     the folder of the shader cache, for a run that is to make every shader again
#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <numeric>
#include <string>
#include <vector>

#include "materialsystem/imesh.h"
#include "materialsystem/materialsystem_config.h"
#include "tier0/dbg.h"

#include "game_files.h"
#include "gmod/imaterialsystem.h"
#include "material_dump_test.h"
#include "material_values_test.h"
#include "model_colour_test.h"
#include "decal_bones_test.h"
#include "flashlight_shadow_test.h"
#include "../sa12/gpu_passes.h"
#include "model_proxy_test.h"
#include "model_prepare_test.h"
#include "entity_draw_test.h"
#include "prop_pass_test.h"
#include "test_console.h"
#include "test_crash.h"
#include "test_files.h"

#include "../dc/host.h"
#include "../sr/bone_pose.h"
#include "../sr/corpus.h"
#include "../sr/gmod/istudiorender_gmod.h"
#include "../sr/lighting.h"

namespace {

int g_failures = 0;
void check(bool ok, const char* what, const std::string& detail = {}) {
    std::printf("  %s: %s%s%s\n", ok ? "ok  " : "FAIL", what, detail.empty() ? "" : " - ", detail.c_str());
    if (!ok) ++g_failures;
}

int g_width = 640, g_height = 480;     // of the window; the size= option
constexpr unsigned char kClear[3] = {10, 20, 30};
constexpr int kFlexesConverted = 0x4000;    // the model cache has turned the flex vertices of old files into the form the renderer reads
constexpr size_t kLoadedAtOnce = 24;
constexpr int kLoadsPerFrame = 3;

std::string g_model;    // what is being loaded, drawn or unloaded, for a crash
LONG WINAPI reportCrash(EXCEPTION_POINTERS* pointers) {
    std::printf("  FAIL: a crash, last model %s\n", g_model.c_str());
    return printCrash(pointers);
}

// What the game's DLLs say, on the test's output; Error() would open a box and end the process.
std::string g_console;
SpewRetval_t printSpew(SpewType_t type, const tchar* message) {
    if (type == SPEW_WARNING) g_console += message;
    if (type == SPEW_WARNING || type == SPEW_ERROR || type == SPEW_ASSERT) std::printf("  the game's DLLs say: %s", message);
    return type == SPEW_ERROR ? SPEW_ABORT : SPEW_CONTINUE;
}

// The vertex file as the engine's cache hands it out: the runs of the fixup table copied behind each other.
std::vector<uint8_t> withoutFixups(const std::vector<uint8_t>& file) {
    std::vector<uint8_t> out = file;
    sr::VvdHeader header;
    std::memcpy(&header, file.data(), sizeof header);
    if (header.numFixups <= 0) return out;
    size_t vertex = 0;
    for (int i = 0; i < header.numFixups; ++i) {
        sr::VvdFixup fixup;
        std::memcpy(&fixup, file.data() + header.fixupTableStart + i * sizeof fixup, sizeof fixup);
        const size_t from = static_cast<size_t>(fixup.sourceVertexId), count = static_cast<size_t>(fixup.numVertexes);
        std::memcpy(out.data() + header.vertexDataStart + vertex * sizeof(sr::VvdVertex), file.data() + header.vertexDataStart + from * sizeof(sr::VvdVertex), count * sizeof(sr::VvdVertex));
        if (header.tangentDataStart)
            std::memcpy(out.data() + header.tangentDataStart + vertex * sizeof(sr::Vec4), file.data() + header.tangentDataStart + from * sizeof(sr::Vec4), count * sizeof(sr::Vec4));
        vertex += count;
    }
    header.numFixups = 0;
    std::memcpy(out.data(), &header, sizeof header);
    return out;
}

// What the model cache makes of the flexes of an old file, which has them as half floats: fixed point.
void convertFlexes(std::vector<uint8_t>& file) {
    sr::MdlView mdl;
    std::string error;
    if (!mdl.open(file.data(), file.size(), &error) || (mdl.header().flags & kFlexesConverted)) return;
    const auto each = [](int count, auto&& visit) { for (int i = 0; i < count; ++i) visit(i); };
    each(mdl.header().numBodyParts, [&](int part) {
        const sr::MdlBodyPart* body = mdl.bodyPart(part);
        each(body ? body->numModels : 0, [&](int which) {
            const sr::MdlModel* model = mdl.model(*body, which);
            each(model ? model->numMeshes : 0, [&](int m) {
                const sr::MdlMesh* mesh = mdl.mesh(*model, m);
                each(mesh ? mesh->numFlexes : 0, [&](int f) {
                    const sr::MdlFlex* flex = mdl.flex(*mesh, f);
                    if (!flex) return;
                    const size_t stride = flex->vertAnimType == sr::kVertAnimWrinkleType ? sr::kMdlVertAnimWrinkleBytes : sr::kMdlVertAnimBytes;
                    const size_t first = static_cast<size_t>(reinterpret_cast<const uint8_t*>(flex) - file.data()) + static_cast<size_t>(flex->vertIndex);
                    if (first + stride * static_cast<size_t>(flex->numVerts) > file.size()) return;
                    each(flex->numVerts, [&](int v) {
                        for (size_t at = first + stride * static_cast<size_t>(v) + 4, end = at + stride - 4; at < end; at += 2) {
                            uint16_t half;
                            std::memcpy(&half, &file[at], sizeof half);
                            const float value = std::ldexp(static_cast<float>((half & 0x3FF) | ((half & 0x7C00) ? 0x400 : 0)), (std::max)((half >> 10) & 31, 1) - 25) * (half & 0x8000 ? -1.0f : 1.0f);
                            const auto fixed = static_cast<int16_t>(std::clamp(value / sr::kDefaultVertAnimScale, -32767.0f, 32767.0f));
                            std::memcpy(&file[at], &fixed, sizeof fixed);
                        }
                    });
                });
            });
        });
    });
    reinterpret_cast<sr::MdlHeader*>(file.data())->flags |= kFlexesConverted;
}

struct Model {
    std::string name;
    sr::ModelFiles files;
    sr::StudioHardwareData hardware{};
    sr::DecalHandle decals = nullptr;
    std::vector<std::array<float, 12>> bones;
    std::vector<float> flexes;
    bool coloursChecked = false, proxiesChecked = false;
    int framesDrawn = 0;
};
std::vector<std::unique_ptr<Model>> g_models;

// VStudioDataCache005 and MDLCache004: every slot answers nothing, but for the vertex file.
struct EmptyInterface {
    void* slots[96];
    void** table = slots;
};
void* answerNothing() { return nullptr; }
bool connectNothing() { return true; }
void* cacheVertexData(void*, void* header) {
    for (const auto& model : g_models) {
        if (model->files.mdl.data() == header) return model->files.vvd.data();
    }
    return nullptr;
}
EmptyInterface g_studioDataCache, g_modelCache;

g64ms::CreateInterfaceFn g_materialSystemFactory;
g64ms::IMaterialSystem* g_materialSystem = nullptr;
// The file system of the run: the test's own, or a real filesystem_stdio.dll.
void* g_fileSystem = nullptr;
void* connectFactory(const char* name, int* returnCode) {
    if (!std::strcmp(name, "VEngineCvar004")) return gameConsole();
    if (g_fileSystem && !std::strcmp(name, "VFileSystem022")) return g_fileSystem;
    if (g_fileSystem && !std::strcmp(name, "VBaseFileSystem011")) return static_cast<void**>(g_fileSystem) + 1;
    if (void* found = engineFactory(name, returnCode)) return found;
    // The engine's factory asks every system it has loaded, so the material system finds its own hardware config through it.
    return g_materialSystem ? g_materialSystem->QueryInterface(name) : nullptr;
}

void* studioFactory(const char* name, int* returnCode) {
    if (returnCode) *returnCode = 0;
    if (!std::strcmp(name, "VStudioDataCache005")) return &g_studioDataCache.table;
    if (!std::strcmp(name, "MDLCache004")) return &g_modelCache.table;
    if (void* found = connectFactory(name, returnCode)) return found;
    return g_materialSystemFactory(name, returnCode);
}

std::string fullPath(const char* path) {
    char full[MAX_PATH];
    return std::string(full, GetFullPathNameA(path, MAX_PATH, full, nullptr));
}

// A square of 2 * half that faces the eye of the pictures, both its sides.
// Whether a strip group of the model as it is drawn near is not marked for the hardware's skinning.
bool skinnedOnCpu(const sr::ModelFiles& files) {
    sr::MdlView mdl;
    sr::VtxView vtx;
    std::string error;
    if (!mdl.open(files.mdl.data(), files.mdl.size(), &error) || !vtx.open(files.vtx.data(), files.vtx.size(), mdl, &error)) return false;
    for (int b = 0; const sr::VtxBodyPart* part = vtx.bodyPart(b); ++b)
        for (int m = 0; const sr::VtxModel* model = vtx.model(*part, m); ++m)
            if (const sr::VtxModelLod* lod = vtx.lod(*model, 0))
                for (int k = 0; const sr::VtxMesh* mesh = vtx.mesh(*lod, k); ++k)
                    for (int g = 0; const sr::VtxStripGroup* group = vtx.stripGroup(*mesh, g); ++g)
                        if (!(group->flags & sr::kStripGroupHardwareSkinned)) return true;
    return false;
}

::IMesh* makeSquare(g64ms::IMatRenderContext& context, g64ms::IMaterial& material, float half) {
    ::IMesh* mesh = context.CreateStaticMesh(material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED, "Other textures");
    MeshDesc_t desc;
    mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
    mesh->LockMesh(4, 12, desc);
    if (desc.m_pPosition) std::memset(desc.m_pPosition, 0, static_cast<size_t>(desc.m_ActualVertexSize) * 4);
    for (int v = 0; v < 4; ++v) {
        const float y = v == 1 || v == 2 ? half : -half, z = v >= 2 ? half : -half;
        const auto put = [&](float* start, int stride, std::initializer_list<float> values) {
            if (stride) std::copy(values.begin(), values.end(), reinterpret_cast<float*>(reinterpret_cast<char*>(start) + v * stride));
        };
        put(desc.m_pPosition, desc.m_VertexSize_Position, {0.0f, y, z});
        put(desc.m_pNormal, desc.m_VertexSize_Normal, {-1.0f, 0.0f, 0.0f});
        put(desc.m_pTexCoord[0], desc.m_VertexSize_TexCoord[0], {0.5f, 0.5f});
    }
    constexpr int kCorners[12] = {0, 1, 2, 0, 2, 3, 0, 2, 1, 0, 3, 2};
    for (int i = 0; i < 12; ++i) desc.m_pIndices[i] = static_cast<unsigned short>(desc.m_nFirstVertex + kCorners[i]);
    mesh->UnlockMesh(4, 12, desc);
    return mesh;
}

// name=value among the arguments.
std::string option(int argc, char** argv, const char* name, const char* fallback) {
    const std::string prefix = std::string(name) + "=";
    for (int i = 2; i < argc; ++i) {
        if (std::string(argv[i]).compare(0, prefix.size(), prefix) == 0) return argv[i] + prefix.size();
    }
    return fallback;
}

}   // namespace

// The bones of the model as its file has it: every bone undoes its pose.
void setRestPose(const std::vector<sr::BonePose>& poses, sr::Matrix3x4* bones) {
    for (size_t b = 0; b < poses.size(); ++b) {
        const auto& in = reinterpret_cast<const float(&)[3][4]>(poses[b].poseToBone);
        auto& out = reinterpret_cast<float(&)[3][4]>(bones[b]);
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) out[r][c] = in[c][r];
            out[r][3] = -(in[0][r] * in[0][3] + in[1][r] * in[1][3] + in[2][r] * in[2][3]);
        }
    }
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) return std::printf("usage: moduletest <0|1|2> [studio=game|ours] [system=ours|game] [files=test|game|ours] [renderer=ours|game] [models=400]\n"), 2;
    const std::string mode = argv[1];
    const std::string studioName = option(argc, argv, "studio", "game"), systemName = option(argc, argv, "system", "ours"),
                      filesName = option(argc, argv, "files", "test"), rendererName = option(argc, argv, "renderer", "ours");
    const size_t modelCount = static_cast<size_t>(std::atoi(option(argc, argv, "models", "400").c_str()));
    if (const std::string size = option(argc, argv, "size", ""); !size.empty() && (sscanf_s(size.c_str(), "%dx%d", &g_width, &g_height) != 2 || g_width < 64 || g_height < 64))
        return std::printf("size=%s: not a width and a height\n", size.c_str()), 1;
    const std::string root = dctest::kGameDir, bin = root + "\\bin\\win64";
    std::printf("moduletest: studiorender %s, materialsystem %s, filesystem %s, mode %s\n", studioName.c_str(), systemName.c_str(), filesName.c_str(), mode.c_str());
    SetUnhandledExceptionFilter(&reportCrash);
    using SetSpew = void (*)(SpewOutputFunc_t);
    if (const auto setSpew = reinterpret_cast<SetSpew>(GetProcAddress(GetModuleHandleA("tier0.dll"), "SpewOutputFunc"))) setSpew(&printSpew);
    SetEnvironmentVariableA("G64_MATSYS_MODE", mode.c_str());
    if (!GetEnvironmentVariableA("SA12_DEBUG", nullptr, 0)) SetEnvironmentVariableA("SA12_DEBUG", "1");
    SetEnvironmentVariableA("G64_SHADER_DLL_DIR", bin.c_str());
    SetEnvironmentVariableA("G64_GAME_ROOT", root.c_str());
    if (!g_files.mount(root + "\\")) return std::printf("game packs not found under %s\n", root.c_str()), 1;

    dctest::FileSystemHost realFiles;
    if (filesName != "test") {
        if (!realFiles.load(filesName == "ours" ? fullPath("obj\\fs\\filesystem_stdio.dll") : bin + "\\filesystem_stdio.dll")) return std::printf("filesystem_stdio.dll does not load\n"), 1;
        realFiles.mountGameContent();
        for (const std::string& pack : sr::defaultPacks(root)) conform::vcall<void>(realFiles.object(), conform::M_AddSearchPath, pack.c_str(), "GAME", 0);
        g_fileSystem = realFiles.object();
    }

    const bool gameSystem = systemName == "game";
    if (const std::string cache = option(argc, argv, "cache", ""); !cache.empty()) {
        const HMODULE renderer = LoadLibraryExA(fullPath("obj\\g64render.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        const auto setFolder = renderer ? reinterpret_cast<void (*)(const wchar_t*)>(GetProcAddress(renderer, "Sa12SetDataFolder")) : nullptr;
        if (!setFolder) return std::printf("g64render.dll has no Sa12SetDataFolder\n"), 1;
        setFolder(std::filesystem::path(cache).c_str());
    }
    if (studioName == "ours") {
        // Our studio renderer flexes on the graphics card only; gthruster64.dll tells the renderer so before anything asks it.
        const HMODULE renderer = LoadLibraryExA(fullPath("obj\\g64render.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        const auto setGpuFlex = renderer ? reinterpret_cast<void (*)(bool)>(GetProcAddress(renderer, "Sa12SetGpuFlex")) : nullptr;
        if (!setGpuFlex) return std::printf("g64render.dll has no Sa12SetGpuFlex\n"), 1;
        setGpuFlex(true);
    }
    const HMODULE dll = LoadLibraryExA((gameSystem ? bin + "\\materialsystem.dll" : fullPath("obj\\matsystem\\materialsystem.dll")).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!dll) return std::printf("materialsystem.dll does not load\n"), 1;
    g_materialSystemFactory = reinterpret_cast<g64ms::CreateInterfaceFn>(GetProcAddress(dll, "CreateInterface"));
    auto* system = static_cast<g64ms::IMaterialSystem*>(g_materialSystemFactory("VMaterialSystem080", nullptr));
    g_materialSystem = system;
    if (gameSystem && system) system->SetShaderAPI((rendererName == "ours" ? fullPath("obj\\sa12\\shaderapidx9.dll") : bin + "\\shaderapidx9.dll").c_str());
    if (gameSystem && rendererName == "ours") {
        // Our renderer reads the game's shaders from the folder of the running game, which this program is not in. Our material system tells it
        // the folder; the game's cannot, and every draw with a shader was left out.
        const HMODULE renderer = LoadLibraryExA(fullPath("obj\\g64render.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        const auto setGameRoot = renderer ? reinterpret_cast<void (*)(const wchar_t*)>(GetProcAddress(renderer, "Sa12SetGameRoot")) : nullptr;
        if (!setGameRoot) return std::printf("g64render.dll has no Sa12SetGameRoot\n"), 1;
        setGameRoot(std::filesystem::path(root).c_str());
    }
    if (!system || !system->Connect(&connectFactory) || static_cast<::IAppSystem*>(system)->Init() != INIT_OK) return std::printf("no material system\n"), 1;
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"moduletest";
    RegisterClassW(&wc);
    HWND window = CreateWindowExW(0, wc.lpszClassName, wc.lpszClassName, WS_OVERLAPPEDWINDOW, 0, 0, g_width, g_height, nullptr, nullptr, wc.hInstance, nullptr);
    MaterialSystem_Config_t config;
    config.m_VideoMode.m_Width = g_width;
    config.m_VideoMode.m_Height = g_height;
    config.SetFlag(MATSYS_VIDCFG_FLAGS_WINDOWED, true);
    config.dxSupportLevel = 95;   // as the game runs; stock starts at 80 otherwise
    const std::string calls = option(argc, argv, "calls", ""), callsAgainst = option(argc, argv, "callsagainst", ""), pictures = option(argc, argv, "pictures", ""),
                      picturesAgainst = option(argc, argv, "picturesagainst", "");
    // The renderer leaves a draw out while its pipeline is being made: a picture would lack that pass.
    const bool decalBones = option(argc, argv, "decals", "0") == "1", flashlightShadows = option(argc, argv, "shadows", "0") == "1";
    if (flashlightShadows && rendererName == "ours") {
        const HMODULE renderer = LoadLibraryExA(fullPath("obj\\g64render.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        const auto setQuality = renderer ? reinterpret_cast<void (*)(bool, bool, bool, bool, bool, bool, bool)>(GetProcAddress(renderer, "Sa12SetImageQuality")) : nullptr;
        if (!setQuality) return std::printf("g64render.dll has no Sa12SetImageQuality\n"), 1;
        const std::string quality = option(argc, argv, "quality", "");
        const auto on = [&](const char* name) { return quality.find(name) != std::string::npos; };
        setQuality(false, false, false, false, on("soft"), false, on("reversed"));
        if (const auto setLog = reinterpret_cast<void (*)(void (*)(const char*), g64ms::CreateInterfaceFn)>(GetProcAddress(renderer, "Sa12SetLog")))
            setLog([](const char* line) { std::printf("  renderer: %s\n", line); }, nullptr);
    }
    if (!pictures.empty() || !picturesAgainst.empty() || decalBones || flashlightShadows) SetEnvironmentVariableA("SA12_SYNC_SHADERS", "1");
    config.m_bShadowDepthTexture = config.m_bSupportFlashlight = true;   // as in the game's console; the shaders bind no shadow map otherwise
    if (!system->SetMode(window, config)) return std::printf("SetMode failed\n"), 1;
    // As the engine after SetMode: the configuration has what is in the console now. The game's system goes to full screen with it here, and the
    // flashlight's filter follows the size of the back buffer.
    if (flashlightShadows && !gameSystem) system->UpdateConfig(false);
    system->ModInit();
    parity::RecordedProxies proxies;
    if (!calls.empty() || !callsAgainst.empty() || !pictures.empty() || !picturesAgainst.empty() || option(argc, argv, "proppass", "0") == "1" ||
        option(argc, argv, "entities", "0") != "0") system->SetMaterialProxyFactory(&proxies);

    for (EmptyInterface* empty : {&g_studioDataCache, &g_modelCache}) {
        std::fill(std::begin(empty->slots), std::end(empty->slots), reinterpret_cast<void*>(&answerNothing));
        empty->slots[0] = reinterpret_cast<void*>(&connectNothing);
    }
    g_studioDataCache.slots[6] = reinterpret_cast<void*>(&cacheVertexData);
    const HMODULE studioDll = LoadLibraryExA((studioName == "ours" ? fullPath("obj\\sr\\studiorender.dll") : bin + "\\studiorender.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!studioDll) return std::printf("studiorender.dll does not load\n"), 1;
    const auto createStudio = reinterpret_cast<g64ms::CreateInterfaceFn>(GetProcAddress(studioDll, "CreateInterface"));
    auto* studio = static_cast<sr::IStudioRenderGMod*>(createStudio("VStudioRender025", nullptr));
    check(studio && studio->Connect(&studioFactory) && studio->Init() == INIT_OK, "the studio renderer connects to the material system");
    if (g_failures) return 1;
    if (const std::string dump = option(argc, argv, "dump", ""), against = option(argc, argv, "against", ""); !dump.empty() || !against.empty()) {
        auto* hardware = static_cast<IMaterialSystemHardwareConfig*>(system->GetHardwareConfig(MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION, nullptr));
        hardware->SetHDREnabled(option(argc, argv, "hdr", "1") == "1");
        const auto count = [&](const char* name, const char* fallback) { return static_cast<size_t>(std::atoi(option(argc, argv, name, fallback).c_str())); };
        std::vector<std::string> names = parity::MaterialDump::chosen(sr::defaultPacks(root), count("plain", "1000"), count("special", "250"));
        if (option(argc, argv, "order", "forward") == "backward") std::reverse(names.begin(), names.end());
        g_console.clear();
        parity::MaterialDump::Records records = parity::MaterialDump::read(*system, names, [] {
            // A window that answers no messages for some seconds loses stock's device, and the shaders then check less.
            for (MSG message; PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE);) DispatchMessageW(&message);
        });
        // env_cubemap once the engine has said that there is no cubemap.
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BindLocalCubemap(nullptr);
        records["(no cubemap bound)"] = parity::MaterialDump::read(*system, {"models/props_c17/furniturefridge001a"}).begin()->second;
        system->Flush(true);
        // Warnings of the game's shaders wait in tier0 until the next message or this call, which the client makes.
        if (const auto flush = reinterpret_cast<void (*)()>(GetProcAddress(GetModuleHandleA("tier0.dll"), "GMOD_SpewBufferFlush"))) flush();
        // The console's lines in any order: ours loads on several threads.
        parity::MaterialDump::Record& said = records["(console)"];
        for (size_t at = 0, end; at < g_console.size(); at = end + 1) {
            end = (std::min)(g_console.find('\n', at), g_console.size());
            // Not compared: shaders only the game's own renderer looks for here.
            std::string line = g_console.substr(at, end - at);
            // A key is shown in the letters the process first met its name in, which the order of the files decides.
            if (line.starts_with("Ignoring material flag")) std::transform(line.begin(), line.end(), line.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            const auto starts = [&](const char* text) { return line.starts_with(text); };
            if (end > at && !starts("Couldn't load")) said.push_back(line + "\tsaid");
        }
        std::sort(said.begin(), said.end());
        // Stock reads a texture's header twice, and says twice what is wrong with it.
        const auto last = std::unique(said.begin(), said.end(), [](const std::string& a, const std::string& b) { return a == b && a.find("VTF") != std::string::npos; });
        said.erase(last, said.end());
        std::printf("  %zu materials, HDR type %d, dx level %d\n", names.size(), static_cast<int>(hardware->GetHDRType()), hardware->GetDXSupportLevel());
        if (!dump.empty()) check(parity::MaterialDump::write(dump, records), "the materials are written down");
        else {
            const parity::MaterialDump::Records stock = parity::MaterialDump::load(against);
            const size_t differing = parity::MaterialDump::compare(stock, records);
            check(stock.size() == records.size() && differing == 0, "every material shows Lua what stock's does", std::to_string(differing) + " of " + std::to_string(stock.size()) + " differ");
        }
        std::fflush(stdout);
        TerminateProcess(GetCurrentProcess(), g_failures ? 1 : 0);
    }
    // What Lua's GetKeyValues shows; run over the game's own material system too (system=game).
    size_t varCount = 0, otherCase = 0;
    for (const char* name : {"gm_construct/water_13", "brick/brickfloor001a", "models/props_c17/oil_drum001a", "sprites/light_glow02_add"}) {
        g64ms::IMaterial* material = system->FindMaterial(name, "Other textures", true, nullptr);
        g64ms::IMaterialVar** vars = material->GetShaderParams();
        for (int v = 0; v < material->ShaderParamCount(); ++v) {
            const std::string varName = vars[v]->GetName();
            ++varCount;
            otherCase += std::any_of(varName.begin(), varName.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
        }
    }
    check(varCount > 100 && otherCase == 0, "the names of material variables are in lower case", std::to_string(otherCase) + " of " + std::to_string(varCount) + " are not");
    // It changes the configuration, and the game's system goes to full screen with that: the flashlight's filter follows the size of the back buffer.
    if (!flashlightShadows) parity::MaterialValuesTest(*system, g_console, check).run();
    sr::StudioRenderConfig studioConfig = {};
    studioConfig.maxDecalsPerModel = 10;
    studioConfig.drawEntities = 1;
    studioConfig.eyeGlintPixelWidthLodThreshold = 0.0f;
    // As the engine sets it: eyes that move, teeth, eyes, flexes. Bits 2 and 3 leave out what stock draws on the hardware and in software.
    studioConfig.flags = 0x1 | (1u << 4) | sr::kConfigEyes | sr::kConfigFlex;
    studio->UpdateConfig(studioConfig);

    sr::PackLibrary library;
    // Only the models of one folder, for files the game's packs have none like.
    const std::string folder = option(argc, argv, "folder", "");
    if (folder.empty()) library.mount(sr::defaultPacks(root));
    else library.mountFolder(folder);
    if (decalBones || flashlightShadows) {
        parity::DecalBonesTest::Screen screen;
        screen.width = g_width;
        screen.height = g_height;
        screen.look = [&](const sr::Vec3& eye) {
            g64ms::IMatRenderContext* ctx = system->GetRenderContext();
            ctx->ClearColor3ub(255, 0, 255);   // no part of a model has it, dark or lit
            ctx->ClearBuffers(true, true, false);
            ctx->MatrixMode(MATERIAL_PROJECTION);
            ctx->LoadIdentity();
            ctx->PerspectiveX(70.0f, static_cast<float>(g_width) / g_height, 1.0f, 100000.0f);
            ctx->MatrixMode(MATERIAL_VIEW);
            ctx->LoadIdentity();
            ctx->Rotate(-90, 1, 0, 0);
            ctx->Rotate(90, 0, 0, 1);
            ctx->Translate(-eye.x, -eye.y, -eye.z);
            ctx->MatrixMode(MATERIAL_MODEL);
            ctx->LoadIdentity();
            studio->SetViewState(eye, {0, -1, 0}, {0, 0, 1}, {1, 0, 0});
            const float white[3] = {1, 1, 1};
            studio->SetColorModulation(white);
            studio->SetAlphaModulation(1.0f);
            const std::vector<sr::Vec4> ambient(6, {0.6f, 0.6f, 0.6f, 1.0f});
            studio->SetAmbientLightColorsVec4(ambient.data());
            studio->SetLocalLights(0, nullptr);
        };
        screen.read = [&] {
            parity::DecalBonesTest::Picture seen(static_cast<size_t>(g_width) * g_height * 4);
            system->GetRenderContext()->ReadPixels(0, 0, g_width, g_height, seen.data(), IMAGE_FORMAT_RGBA8888);
            return seen;
        };
        const auto beginFrame = [&] {
            system->BeginFrame(0.015f);
            g64ms::IMatRenderContext* ctx = system->GetRenderContext();
            ctx->BeginRender();
            ctx->Viewport(0, 0, g_width, g_height);
            studio->BeginFrame();
        };
        const auto endFrame = [&] {
            studio->EndFrame();
            system->GetRenderContext()->EndRender();
            system->EndFrame();
            system->SwapBuffers();
        };
        screen.nextFrame = [&] {
            endFrame();
            beginFrame();
        };
        if (flashlightShadows) {
            using Shadows = parity::FlashlightShadowTest;
            const std::string shots = option(argc, argv, "shots", "");
            constexpr double kCleanGrain = 0.1;    // of 255
            constexpr int kMoves = 16;
            Shadows shadows(*system, *studio, screen, std::atoi(option(argc, argv, "map", "1024").c_str()));
            const HMODULE renderer = GetModuleHandleA("g64render.dll");
            const auto passTotals = renderer ? reinterpret_cast<uint64_t (*)(sa12::GpuPassTotals*)>(GetProcAddress(renderer, "Sa12GpuPassTotals")) : nullptr;
            const auto samplePasses = renderer ? reinterpret_cast<void (*)(uint32_t, uint32_t)>(GetProcAddress(renderer, "Sa12SampleGpuPasses")) : nullptr;
            const bool cost = option(argc, argv, "cost", "0") == "1";
            if (cost && (!passTotals || !samplePasses)) return std::printf("no GPU timestamps without our renderer\n"), 1;
            if (cost) samplePasses(1, 0);
            shadows.gpuTime = [&] {
                sa12::GpuPassTotals totals;
                const uint64_t frequency = passTotals(&totals);
                const uint64_t ticks = std::accumulate(std::begin(totals.ticks), std::end(totals.ticks), uint64_t{0});
                return Shadows::GpuTime{1000.0 * static_cast<double>(ticks) / static_cast<double>(frequency), totals.frames};
            };
            for (const char* name : {"models/props_c17/furniturefridge001a.mdl", "models/props_c17/oildrum001.mdl", "models/props_c17/fence01a.mdl"}) {
                auto model = std::make_unique<Model>();
                model->name = g_model = name;
                if (!library.loadModel(name, model->files)) { check(false, "the model is there", name); continue; }
                model->files.vvd = withoutFixups(model->files.vvd);
                g_models.push_back(std::move(model));
                Model& placed = *g_models.back();
                check(studio->LoadModel(placed.files.mdl.data(), placed.files.vtx.data(), &placed.hardware), "the model loads", name);
                beginFrame();
                if (cost) {
                    shadows.cost(placed.files, placed.hardware);
                    endFrame();
                    studio->UnloadModel(&placed.hardware);
                    g_models.pop_back();
                    break;      // the first of them has a flat front that fills the picture
                }
                double alone = 0;
                for (const Shadows::Case& shadow : {Shadows::Case{"unbiased", 0.0f, 0.0f, 60.0f, false}, {"near", 2.0f, 0.0001f, 60.0f, false}, {"far", 2.0f, 0.0001f, 200.0f, false},
                                                    {"alone", 2.0f, 0.0001f, 100.0f, false}, {"caster", 2.0f, 0.0001f, 100.0f, true}}) {
                    const std::string stem = std::filesystem::path(name).stem().string() + "-" + shadow.name;
                    const Shadows::Seen seen = shadows.run(shadow, placed.files, placed.hardware, shots.empty() ? shots : shots + "-" + stem + ".ppm",
                                                               option(argc, argv, "moves", "0") == "1" ? kMoves : 0);
                    char detail[160];
                    std::snprintf(detail, sizeof detail, "%s: body %zu, dark %.3f, grain %.3f", stem.c_str(), seen.body, seen.dark, seen.grain);
                    std::printf("  %s\n", detail);
                    const bool tunedSize = g_width == 640 && g_height == 480;      // larger pictures have less of a step between neighbours
                    if (shadow.slopeBias == 0) check(!tunedSize || seen.grain > kCleanGrain, "without a bias the prop's shadow map shows as grain on it", detail);
                    else if (!shadow.caster) check(seen.body > 1000 && seen.grain < kCleanGrain, "with the game's bias the prop's own shadow map leaves its lit side clean", detail);
                    else check(seen.dark > alone + 1, "another prop casts its shadow on it", detail);
                    if (!shadow.caster) alone = seen.dark;
                    else if (option(argc, argv, "moves", "0") == "1") std::printf("  %s, the light moving: %.4f a step on average, %.0f at most\n", stem.c_str(), seen.step, seen.jump);
                }
                endFrame();
                studio->UnloadModel(&placed.hardware);
                g_models.pop_back();
            }
        }
        parity::DecalBonesTest test(*system, *studio, screen, [](bool ok, const std::string& what, const std::string& detail) { check(ok, what.c_str(), detail); });
        for (const char* name : {"models/humans/group01/male_01.mdl", "models/humans/group01/female_01.mdl", "models/zombie/classic.mdl", "models/kleiner.mdl"}) {
            if (!decalBones) break;
            auto model = std::make_unique<Model>();
            model->name = g_model = name;
            if (!library.loadModel(name, model->files)) { check(false, "the model is there", name); continue; }
            model->files.vvd = withoutFixups(model->files.vvd);
            convertFlexes(model->files.mdl);
            g_models.push_back(std::move(model));   // where the model cache looks for the vertices
            Model& placed = *g_models.back();
            check(studio->LoadModel(placed.files.mdl.data(), placed.files.vtx.data(), &placed.hardware), "the model loads", name);
            beginFrame();
            test.run(name, placed.files, placed.hardware);
            endFrame();
            studio->UnloadModel(&placed.hardware);
            g_models.pop_back();
        }
        system->Flush(true);
        studio->Shutdown();
        studio->Disconnect();
        std::printf(g_failures ? "moduletest: %d FAILURES\n" : "moduletest: PASSED (0 failures)\n", g_failures);
        return g_failures ? 1 : 0;
    }
    std::vector<std::string> paths = library.modelPaths();
    // Evenly over all of them, so that characters with flexes and eyes, props and weapons are in it.
    std::vector<std::string> chosen;
    for (size_t i = 0, count = (std::min)(modelCount, paths.size()); i < count; ++i) chosen.push_back(paths[i * paths.size() / count]);

    sr::Material* decal = reinterpret_cast<sr::Material*>(system->FindMaterial("decals/blood1_subrect", "Decal textures", true, nullptr));
    parity::ModelColourTest colours;
    parity::ModelProxyTest proxyCalls(*system, proxies);
    constexpr size_t kProxyModels = 24;
    const bool comparesDraws = !calls.empty() || !callsAgainst.empty() || !pictures.empty() || !picturesAgainst.empty();
    constexpr int kFramesToStream = 3;   // a model is compared when its own textures are there
    g64ms::IMaterial* stand = system->FindMaterial("models/debug/debugwhite", "Other textures", true, nullptr);
    stand->IncrementReferenceCount();
    const bool propPass = option(argc, argv, "proppass", "") == "1", listsFirst = option(argc, argv, "lists", "0") == "1";
    std::chrono::duration<double, std::milli> listTime{}, loadTime{};
    const int entityFrames = std::atoi(option(argc, argv, "entities", "0").c_str());
    bool propsPassed = false, entitiesDrawn = false;
    const size_t loadedAtOnce = propPass || entityFrames ? chosen.size() : kLoadedAtOnce;
    size_t next = 0, loaded = 0, drawn = 0, refused = 0, frames = 0, seen = 0;
    std::vector<unsigned char> pixels(static_cast<size_t>(g_width) * g_height * 4);
    const auto unload = [&](size_t index) {
        Model& model = *g_models[index];
        g_model = model.name;
        if (model.decals) studio->DestroyDecalList(model.decals);
        studio->UnloadModel(&model.hardware);
        g_models.erase(g_models.begin() + static_cast<ptrdiff_t>(index));
    };
    while (next < chosen.size() || !g_models.empty()) {
        ++frames;
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->Viewport(0, 0, g_width, g_height);
        ctx->ClearColor4ub(kClear[0], kClear[1], kClear[2], 255);
        ctx->ClearBuffers(true, true, false);
        studio->BeginFrame();
        // This frame's loads come between its draws.
        const size_t loadAt = g_models.size() / 2;
        for (size_t i = 0; i <= loadAt || i < g_models.size(); ++i) {
            if (i == loadAt) {
                for (int n = 0; n < kLoadsPerFrame && next < chosen.size(); ++n) {
                    auto model = std::make_unique<Model>();
                    model->name = g_model = chosen[next++];
                    if (!library.loadModel(model->name, model->files) || model->files.vtx.empty() || model->files.vvd.empty()) continue;
                    model->files.vvd = withoutFixups(model->files.vvd);
                    auto& header = *reinterpret_cast<sr::MdlHeader*>(model->files.mdl.data());
                    convertFlexes(model->files.mdl);
                    model->bones.assign(static_cast<size_t>((std::max)(header.numBones, 1)), {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
                    if (sr::MdlView mdl; !folder.empty() && header.numBones > 1 && mdl.open(model->files.mdl.data(), model->files.mdl.size(), nullptr))
                        setRestPose(sr::readBonePoses(mdl), reinterpret_cast<sr::Matrix3x4*>(model->bones.data()));
                    model->flexes.assign(static_cast<size_t>((std::max)(header.numFlexDesc, 1)), 0.5f);
                    g_models.push_back(std::move(model));
                    Model& placed = *g_models.back();
                    const auto listing = std::chrono::steady_clock::now();
                    if (listsFirst) {
                        std::array<sr::Material*, 128> list;
                        studio->GetMaterialList(placed.files.mdl.data(), static_cast<int>(list.size()), list.data());
                    }
                    const auto loading = std::chrono::steady_clock::now();
                    const bool built = studio->LoadModel(placed.files.mdl.data(), placed.files.vtx.data(), &placed.hardware);
                    listTime += loading - listing;
                    loadTime += std::chrono::steady_clock::now() - loading;
                    if (!built) {
                        ++refused;
                        g_models.pop_back();
                        continue;
                    }
                    ++loaded;
                    placed.decals = studio->CreateDecalList(&placed.hardware);
                }
            }
            if (i >= g_models.size()) break;
            Model& model = *g_models[i];
            g_model = model.name;
            const auto& header = *reinterpret_cast<const sr::MdlHeader*>(model.files.mdl.data());
            const float radius = (std::max)({header.hullMax.x - header.hullMin.x, header.hullMax.y - header.hullMin.y, header.hullMax.z - header.hullMin.z, 1.0f});
            const float middle[3] = {(header.hullMin.x + header.hullMax.x) / 2, (header.hullMin.y + header.hullMax.y) / 2, (header.hullMin.z + header.hullMax.z) / 2};
            ctx->MatrixMode(MATERIAL_PROJECTION);
            ctx->LoadIdentity();
            ctx->PerspectiveX(70.0f, static_cast<float>(g_width) / g_height, 1.0f, 100000.0f);
            ctx->MatrixMode(MATERIAL_VIEW);
            ctx->LoadIdentity();
            ctx->Rotate(-90, 1, 0, 0);
            ctx->Rotate(90, 0, 0, 1);
            ctx->Translate(radius * 1.5f - middle[0], -middle[1], -middle[2]);
            ctx->MatrixMode(MATERIAL_MODEL);
            ctx->LoadIdentity();
            const sr::Vec3 eye = {middle[0] - radius * 1.5f, middle[1], middle[2]};
            studio->SetViewState(eye, {0, -1, 0}, {0, 0, 1}, {1, 0, 0});
            sr::Vec4 ambient[6];
            for (sr::Vec4& side : ambient) side = {0.6f, 0.6f, 0.6f, 1.0f};
            studio->SetAmbientLightColorsVec4(ambient);
            studio->SetLocalLights(0, nullptr);
            const float white[3] = {1, 1, 1};
            studio->SetColorModulation(white);
            studio->SetAlphaModulation(1.0f);
            auto* bones = reinterpret_cast<sr::Matrix3x4*>(model.bones.data());
            if (frames % 4 == 0 && model.decals) {
                float ray[24] = {};    // Ray_t: the start, the way, no box
                ray[0] = eye.x; ray[1] = eye.y; ray[2] = eye.z;
                ray[4] = radius * 3;
                studio->AddDecal(model.decals, model.files.mdl.data(), bones, ray, {0, 0, 1}, decal, radius / 8, 0, false, 8, 0.0f, 0.0f);
            }
            sr::DrawModelInfo info = {};
            info.studioHdr = model.files.mdl.data();
            info.hardwareData = &model.hardware;
            info.decals = model.decals;
            info.lod = static_cast<int>((frames + i) % 3) == 2 ? sr::kLodComputed : 0;
            info.body = static_cast<int>(frames);
            for (sr::Vec3& side : info.ambientCube) side = {0.6f, 0.6f, 0.6f};
            bool grimace = false;   // every third flex in full, as all by half nearly cancel each other out
            const auto drawAll = [&](int flags) {
                float* flexes = nullptr;
                float* delayed = nullptr;
                if (header.numFlexDesc > 0) {
                    studio->LockFlexWeights(header.numFlexDesc, &flexes, &delayed);
                    for (int f = 0; f < header.numFlexDesc; ++f) flexes[f] = delayed[f] = !grimace ? 0.5f : f % 3 == 0 ? 1.0f : 0.0f;
                    studio->UnlockFlexWeights();
                }
                sr::DrawModelResults results = {};
                studio->DrawModel(&results, info, bones, flexes, delayed, {0, 0, 0}, flags);
                ++drawn;
            };
            if (header.numBones == 1 && frames % 2 == 0) {
                studio->DrawModelStaticProp(info, *bones, 0);
                ++drawn;
            } else {
                drawAll(0);
            }
            drawAll(sr::kDrawShadowDepthTexture);
            ++model.framesDrawn;
            if (!model.coloursChecked) {
                model.coloursChecked = true;
                std::array<sr::Material*, 32> list = {};
                const int listed = studio->GetMaterialList(model.files.mdl.data(), static_cast<int>(list.size()), list.data());
                std::vector<g64ms::IMaterial*> materials;
                for (int m = 0; m < listed; ++m) {
                    auto* material = reinterpret_cast<g64ms::IMaterial*>(list[static_cast<size_t>(m)]);
                    if (std::find(materials.begin(), materials.end(), material) == materials.end()) materials.push_back(material);
                }
                colours.model = model.name;
                info.lod = 0;
                info.decals = nullptr;
                colours.run(*studio, *stand, materials, drawAll);
            }
            if (comparesDraws && model.framesDrawn > kFramesToStream && !model.proxiesChecked && model.decals && proxyCalls.models() < kProxyModels) {
                model.proxiesChecked = true;
                info.lod = 0;
                info.body = 0;
                info.decals = nullptr;
                info.clientEntity = reinterpret_cast<void*>(7);
                // A list of its own: the model's has blood from as many frames as the run took to load it.
                const sr::DecalHandle proxyDecals = studio->CreateDecalList(&model.hardware);
                const auto prop = [&](auto&& draw) { if (header.numBones == 1) draw(); };
                parity::ModelProxyTest::Draws draws;
                draws.model = drawAll;
                draws.staticProp = [&](int flags) { prop([&] { studio->DrawModelStaticProp(info, *bones, flags); }); };
                draws.propDecals = [&] { prop([&] { studio->DrawStaticPropDecals(info, *bones); }); };
                draws.propShadows = [&] { prop([&] { studio->DrawStaticPropShadows(info, *bones, 0); }); };
                draws.array = [&](int count) {
                    sr::ModelArrayInstance placed{};
                    std::memcpy(placed.modelToWorld, *bones, sizeof placed.modelToWorld);
                    std::vector<sr::ModelArrayInstance> instances(static_cast<size_t>(count), placed);
                    prop([&] { studio->DrawModelArray(info, count, instances.data(), sizeof(sr::ModelArrayInstance), 0); });
                };
                draws.lookAt = [&](const sr::Vec3& target) { studio->SetEyeViewTarget(model.files.mdl.data(), 0, target); };
                draws.lightEyes = [&](bool on) {
                    sr::LightDesc lamp = {};
                    lamp.type = sr::kLightPoint;
                    lamp.color = {1, 1, 1};
                    lamp.position = {40, 30, 70};   // where the eyes look
                    lamp.attenuation0 = 1.0f;
                    studio->SetLocalLights(on ? 1 : 0, on ? &lamp : nullptr);
                };
                draws.setDecals = [&](sr::DecalHandle decals) { info.decals = decals; };
                std::vector<sr::ColorMeshInfo> colorMeshes(1024);
                draws.setLightmap = [&](g64ms::ITexture* lightmap) {
                    for (sr::ColorMeshInfo& mesh : colorMeshes) mesh.lightmap = lightmap;
                    info.colorMeshes = lightmap ? colorMeshes.data() : nullptr;
                };
                draws.addDecal = [&](g64ms::IMaterial& material) {
                    float ray[24] = {};
                    ray[0] = eye.x; ray[1] = eye.y; ray[2] = eye.z;
                    ray[4] = radius * 3;
                    studio->AddDecal(proxyDecals, model.files.mdl.data(), bones, ray, {0, 0, 1}, reinterpret_cast<sr::Material*>(&material), radius / 8, 0, false, 8, 0.0f, 0.0f);
                };
                ::IMesh* square = nullptr;
                const sr::Matrix3x4 home = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
                draws.renderMesh = [&](g64ms::IMaterial* material) {
                    std::memcpy(bones, home, sizeof home);
                    studio->SetRenderMeshCount(material ? 1 : 0);
                    if (!material) return;
                    // Placed by both the bone and the matrix: it is in the middle with the two together.
                    (*bones)[0][3] = middle[0] - radius;
                    (*bones)[1][3] = middle[1];
                    (*bones)[2][3] = middle[2] + radius;
                    const sr::Matrix4x4 local = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, -radius}, {0, 0, 0, 1}}};
                    if (!square) square = makeSquare(*ctx, *material, radius * 0.2f);
                    studio->SetRenderMesh(0, reinterpret_cast<sr::Mesh*>(square), reinterpret_cast<sr::Material*>(material), local);
                };
                draws.facesFlex = !gameSystem;
                draws.skinnedOnCpu = header.numBones > 1 && skinnedOnCpu(model.files);
                ::IMesh* after = nullptr;
                draws.square = [&] {
                    if (!after) after = makeSquare(*ctx, *ctx->GetCurrentMaterial(), radius * 0.2f);
                    ctx->MatrixMode(MATERIAL_MODEL);
                    ctx->PushMatrix();
                    ctx->LoadIdentity();
                    ctx->Translate(middle[0] - radius, middle[1], middle[2]);
                    after->Draw();
                    ctx->PopMatrix();
                };
                draws.faceDecal = [&](g64ms::IMaterial& material) {
                    sr::MdlView mdl;
                    std::string error;
                    if (header.numFlexDesc == 0 || !mdl.open(model.files.mdl.data(), model.files.mdl.size(), &error)) return false;
                    const std::vector<sr::BonePose> poses = sr::readBonePoses(mdl);
                    const sr::MdlEyeball* eyeball = nullptr;
                    for (int part = 0; part < header.numBodyParts && !eyeball; ++part)
                        if (const sr::MdlBodyPart* body = mdl.bodyPart(part))
                            if (const sr::MdlModel* first = mdl.model(*body, 0); first && first->numEyeballs > 0) eyeball = mdl.eyeball(*first, 0);
                    if (!eyeball || eyeball->bone < 0 || static_cast<size_t>(eyeball->bone) >= poses.size()) return false;
                    setRestPose(poses, bones);
                    const auto& bone = reinterpret_cast<const float(&)[3][4]>(bones[eyeball->bone]);
                    float at[3], ahead[3];
                    for (int r = 0; r < 3; ++r) {
                        at[r] = bone[r][0] * eyeball->org.x + bone[r][1] * eyeball->org.y + bone[r][2] * eyeball->org.z + bone[r][3];
                        ahead[r] = -(bone[r][0] * eyeball->forward.x + bone[r][1] * eyeball->forward.y + bone[r][2] * eyeball->forward.z);   // the file has it into the head
                    }
                    constexpr float kAway = 12.0f, kBelowTheEye = 3.0f, kFaceDecal = 0.2f;   // near: a flex moves it by many pixels
                    grimace = true;
                    at[2] -= kBelowTheEye;
                    const float from[3] = {at[0] + ahead[0] * kAway, at[1] + ahead[1] * kAway, at[2]};
                    ctx->MatrixMode(MATERIAL_VIEW);
                    ctx->LoadIdentity();
                    ctx->Rotate(-90, 1, 0, 0);
                    ctx->Rotate(90, 0, 0, 1);
                    ctx->Rotate(-std::atan2(-ahead[1], -ahead[0]) * 57.29578f, 0, 0, 1);
                    ctx->Translate(-from[0], -from[1], -from[2]);
                    float ray[24] = {};
                    for (int c = 0; c < 3; ++c) ray[c] = from[c], ray[4 + c] = (at[c] - from[c]) * 2;
                    studio->AddDecal(proxyDecals, model.files.mdl.data(), bones, ray, {0, 0, 1}, reinterpret_cast<sr::Material*>(&material), kFaceDecal, 0, false, 8, 0.0f, 0.0f);
                    return true;
                };
                draws.decalPlace = [&] {
                    constexpr int kSide = 256, kWhite = 96;
                    std::vector<unsigned char> seen(static_cast<size_t>(kSide) * kSide * 4);
                    ctx->ReadPixels((g_width - kSide) / 2, (g_height - kSide) / 2, kSide, kSide, seen.data(), IMAGE_FORMAT_RGBA8888);
                    int count = 0, x = 0, y = 0;
                    for (int p = 0; p < kSide * kSide; ++p)
                        if (seen[static_cast<size_t>(p) * 4] > kWhite) ++count, x += p % kSide, y += p / kSide;
                    ctx->ClearColor3ub(kClear[0], kClear[1], kClear[2]);
                    ctx->ClearBuffers(true, true, false);
                    return std::array<int, 3>{count / 16, count ? x / count : 0, count ? y / count : 0};
                };
                draws.outline = [&] {
                    ctx->ReadPixels(0, 0, g_width, g_height, pixels.data(), IMAGE_FORMAT_RGBA8888);
                    long long count = 0, x = 0, y = 0;
                    for (int p = 0; p < g_width * g_height; ++p)
                        if (std::memcmp(&pixels[static_cast<size_t>(p) * 4], kClear, 3) != 0) ++count, x += p % g_width, y += p / g_width;
                    ctx->ClearColor3ub(kClear[0], kClear[1], kClear[2]);
                    ctx->ClearBuffers(true, true, false);
                    return std::array<int, 3>{static_cast<int>(count / 16), count ? static_cast<int>(x / count) : 0, count ? static_cast<int>(y / count) : 0};
                };
                draws.coverage = [&] {
                    std::array<unsigned char, 32 * 32 * 4> seen{};
                    ctx->ReadPixels(g_width / 2 - 16, g_height / 2 - 16, 32, 32, seen.data(), IMAGE_FORMAT_RGBA8888);
                    int alpha = 0;
                    for (size_t p = 3; p < seen.size(); p += 4) alpha += seen[p];
                    ctx->ClearColor4ub(kClear[0], kClear[1], kClear[2], 0);
                    ctx->ClearBuffers(true, true, false);
                    return alpha / (32 * 32);
                };
                draws.picture = [&] {
                    std::array<unsigned char, 32 * 32 * 4> seen{};
                    ctx->ReadPixels(g_width / 2 - 16, g_height / 2 - 16, 32, 32, seen.data(), IMAGE_FORMAT_RGBA8888);
                    std::array<int, 3> mean{};
                    for (size_t p = 0; p < seen.size(); ++p) if (p % 4 < 3) mean[p % 4] += seen[p];
                    for (int& value : mean) value /= 32 * 32;
                    ctx->ClearColor3ub(kClear[0], kClear[1], kClear[2]);   // a model with flexes leaves another
                    ctx->ClearBuffers(true, true, false);
                    return mean;
                };
                proxyCalls.run(model.name, *studio, header.numTextures, proxyDecals, draws);
                studio->DestroyDecalList(proxyDecals);
                for (::IMesh* mesh : {square, after}) if (mesh) ctx->DestroyStaticMesh(mesh);
            }
        }
        if (propPass && next >= chosen.size() && !propsPassed) {
            propsPassed = true;
            const auto get = reinterpret_cast<sr::GetPropPassFn>(GetProcAddress(studioDll, sr::kGetPropPassExport));
            std::vector<parity::PropPassTest::Prop> props;
            for (const auto& model : g_models) {
                if (reinterpret_cast<const sr::MdlHeader*>(model->files.mdl.data())->numBones != 1) continue;
                sr::Material* material = nullptr;
                parity::PropPassTest::Prop prop = {};
                prop.materials = reinterpret_cast<const sr::MdlHeader*>(model->files.mdl.data())->numTextures;
                if (studio->GetMaterialList(model->files.mdl.data(), 1, &material) < 1) continue;
                prop.info.studioHdr = model->files.mdl.data();
                prop.info.hardwareData = &model->hardware;
                prop.material = reinterpret_cast<g64ms::IMaterial*>(material);
                props.push_back(prop);
            }
            if (sr::PropPass* pass = get ? get() : nullptr) parity::PropPassTest(*pass, [](bool ok, const char* what) { check(ok, what); }).run(props);
            else check(false, "the studio renderer has a prop pass");
            std::vector<sr::DrawModelInfo> infos;
            for (const auto& prop : props) infos.push_back(prop.info);
            parity::ModelPrepareTest(*system, *studio, g_width, g_height).run(std::move(infos));
        }
        if (entityFrames && next >= chosen.size() && !entitiesDrawn) {
            entitiesDrawn = true;
            std::vector<parity::EntityDrawTest::Entity> entities;
            for (const auto& model : g_models) {
                sr::MdlView mdl;
                std::string error;
                if (reinterpret_cast<const sr::MdlHeader*>(model->files.mdl.data())->numBones < 2 || !mdl.open(model->files.mdl.data(), model->files.mdl.size(), &error)) continue;
                parity::EntityDrawTest::Entity& entity = entities.emplace_back();
                entity.info = {};
                entity.info.studioHdr = model->files.mdl.data();
                entity.info.hardwareData = &model->hardware;
                entity.bones.resize(model->bones.size());
                setRestPose(sr::readBonePoses(mdl), reinterpret_cast<sr::Matrix3x4*>(entity.bones.data()));
            }
            const auto nextFrame = [&] {
                studio->EndFrame();
                system->GetRenderContext()->EndRender();
                system->EndFrame();
                system->SwapBuffers();
                system->BeginFrame(0.015f);
                system->GetRenderContext()->BeginRender();
                system->GetRenderContext()->Viewport(0, 0, g_width, g_height);
                studio->BeginFrame();
            };
            parity::EntityDrawTest(*system, *studio, g_width, g_height, nextFrame).run(std::move(entities), entityFrames);
            ctx = system->GetRenderContext();
        }
        studio->EndFrame();
        if (frames % 8 == 0) {
            ctx->ReadPixels(0, 0, g_width, g_height, pixels.data(), IMAGE_FORMAT_RGBA8888);
            for (size_t p = 0; p < pixels.size(); p += 4) {
                if (std::memcmp(&pixels[p], kClear, sizeof kClear) != 0) {
                    ++seen;
                    break;
                }
            }
        }
        // The last ones stay until they are compared.
        const bool waits = comparesDraws && std::any_of(g_models.begin(), g_models.end(), [](const auto& model) { return model->framesDrawn <= kFramesToStream; });
        while (g_models.size() > loadedAtOnce || (next >= chosen.size() && !waits && !g_models.empty())) unload(frames % g_models.size());
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
        if (comparesDraws) Sleep(50);
    }
    system->Flush(true);
    std::printf("  %zu frames, %zu models loaded, %zu refused, %zu draws, %zu pictures with something in them\n", frames, loaded, refused, drawn, seen);
    std::printf("  %.1f ms in GetMaterialList before the models' load, %.1f ms in LoadModel\n", listTime.count(), loadTime.count());
    check(colours.models() > 0 && colours.failures() == 0, "the models' colour is in their materials after each draw",
          std::to_string(colours.models()) + " models, " + std::to_string(colours.failures()) + " differences" + (colours.failures() ? ", first " + colours.firstFailure() : ""));
    if (!calls.empty()) check(proxyCalls.write(calls) && proxyCalls.calls() > 0, "the proxies the draws call are written down", std::to_string(proxyCalls.calls()) + " calls, " + std::to_string(proxyCalls.eyeVars()) + " variables of eyes");
    if (!callsAgainst.empty()) {
        const size_t differing = proxyCalls.compare(callsAgainst);
        check(differing == 0 && proxyCalls.calls() > 0, "the draws call the proxies stock's do, in the same order",
              std::to_string(proxyCalls.models()) + " models, " + std::to_string(proxyCalls.calls()) + " calls, " + std::to_string(differing) + " cases differ");
        check(proxyCalls.eyeVars() > 0, "the draws leave the eyes' projections in their materials", std::to_string(proxyCalls.eyeVars()));
        check(proxyCalls.glints() > 0, "eyes in the light have a glint, and their proxies run again after it", std::to_string(proxyCalls.glints()));
        // The game's studio renderer shows nothing in this window.
        if (studioName == "ours") check(proxyCalls.wrongPictures() == 0 && proxyCalls.pictures() > 0, "a proxy's $alpha and $color are drawn, not the draw's",
              std::to_string(proxyCalls.pictures()) + " pictures, " + std::to_string(proxyCalls.wrongPictures()) + " wrong");
    }
    if (!pictures.empty()) check(proxyCalls.writeShots(pictures) && proxyCalls.brightened() >= 3 * proxyCalls.models(), "the flashlight's pictures are written down",
                                 std::to_string(proxyCalls.shots()) + " pictures, " + std::to_string(proxyCalls.brightened()) + " brighter under it");
    if (!picturesAgainst.empty()) {
        const size_t differing = proxyCalls.compareShots(picturesAgainst);
        check(differing == 0 && proxyCalls.brightened() >= 3 * proxyCalls.models(), "a flashlight lights the model, its decals and a mesh in its place as stock's does",
              std::to_string(proxyCalls.shots()) + " pictures, " + std::to_string(proxyCalls.brightened()) + " brighter under it, " + std::to_string(differing) + " differ");
    }
    check(loaded > chosen.size() / 4 && drawn > loaded && seen > 0, "models load, draw and unload");
    studio->Shutdown();
    studio->Disconnect();
    std::printf(g_failures ? "moduletest: %d FAILURES\n" : "moduletest: PASSED (0 failures)\n", g_failures);
    return g_failures ? 1 : 0;
}
