// The game's own studiorender.dll on our material system: what a player runs with mod_studiorender off. It loads models of the game's
// packs while it draws, with and without flexes, decals and shadows, and unloads them, as the engine does with stock's datacache and ours.
// Usage: stockstudiotest <mode> [models] [bin dir]   mode 0 no render queue, 1 queued inline, 2 queued threaded.
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "materialsystem/materialsystem_config.h"
#include "tier0/dbg.h"

#include "game_files.h"
#include "gmod/imaterialsystem.h"
#include "test_console.h"
#include "test_crash.h"
#include "test_files.h"

#include "../sr/corpus.h"
#include "../sr/gmod/istudiorender_gmod.h"

namespace {

int g_failures = 0;
void check(bool ok, const char* what, const std::string& detail = {}) {
    std::printf("  %s: %s%s%s\n", ok ? "ok  " : "FAIL", what, detail.empty() ? "" : " - ", detail.c_str());
    if (!ok) ++g_failures;
}

constexpr int kWidth = 640, kHeight = 480;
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
SpewRetval_t printSpew(SpewType_t type, const tchar* message) {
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

struct Model {
    std::string name;
    sr::ModelFiles files;
    sr::StudioHardwareData hardware{};
    sr::DecalHandle decals = nullptr;
    std::vector<std::array<float, 12>> bones;
    std::vector<float> flexes;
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
void* studioFactory(const char* name, int* returnCode) {
    if (returnCode) *returnCode = 0;
    if (!std::strcmp(name, "VStudioDataCache005")) return &g_studioDataCache.table;
    if (!std::strcmp(name, "MDLCache004")) return &g_modelCache.table;
    if (!std::strcmp(name, "VEngineCvar004")) return gameConsole();
    if (void* found = engineFactory(name, returnCode)) return found;
    return g_materialSystemFactory(name, returnCode);
}

void* connectFactory(const char* name, int* returnCode) {
    if (!std::strcmp(name, "VEngineCvar004")) return gameConsole();
    return engineFactory(name, returnCode);
}

}   // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) return std::printf("usage: stockstudiotest <0|1|2> [models] [bin dir]\n"), 2;
    const std::string mode = argv[1];
    const size_t modelCount = argc > 2 ? static_cast<size_t>(std::atoi(argv[2])) : 400;
    const std::string bin = argc > 3 ? argv[3] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
    std::string root = bin.substr(0, bin.rfind('\\'));
    root = root.substr(0, root.rfind('\\'));
    std::printf("stockstudiotest: the game's studiorender.dll on our material system, mode %s\n", mode.c_str());
    SetUnhandledExceptionFilter(&reportCrash);
    using SetSpew = void (*)(SpewOutputFunc_t);
    if (const auto setSpew = reinterpret_cast<SetSpew>(GetProcAddress(GetModuleHandleA("tier0.dll"), "SpewOutputFunc"))) setSpew(&printSpew);
    SetEnvironmentVariableA("G64_MATSYS_MODE", mode.c_str());
    if (!GetEnvironmentVariableA("SA12_DEBUG", nullptr, 0)) SetEnvironmentVariableA("SA12_DEBUG", "1");
    SetEnvironmentVariableA("G64_SHADER_DLL_DIR", bin.c_str());
    SetEnvironmentVariableA("G64_GAME_ROOT", root.c_str());
    if (!g_files.mount(root + "\\")) return std::printf("game packs not found under %s\n", root.c_str()), 1;

    const HMODULE dll = LoadLibraryA("obj\\matsystem\\materialsystem.dll");
    if (!dll) return std::printf("materialsystem.dll does not load\n"), 1;
    g_materialSystemFactory = reinterpret_cast<g64ms::CreateInterfaceFn>(GetProcAddress(dll, "CreateInterface"));
    auto* system = static_cast<g64ms::IMaterialSystem*>(g_materialSystemFactory("VMaterialSystem080", nullptr));
    if (!system || !system->Connect(&connectFactory) || static_cast<::IAppSystem*>(system)->Init() != INIT_OK) return std::printf("no material system\n"), 1;
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"stockstudiotest";
    RegisterClassW(&wc);
    HWND window = CreateWindowExW(0, wc.lpszClassName, wc.lpszClassName, WS_OVERLAPPEDWINDOW, 0, 0, kWidth, kHeight, nullptr, nullptr, wc.hInstance, nullptr);
    MaterialSystem_Config_t config;
    config.m_VideoMode.m_Width = kWidth;
    config.m_VideoMode.m_Height = kHeight;
    config.SetFlag(MATSYS_VIDCFG_FLAGS_WINDOWED, true);
    if (!system->SetMode(window, config)) return std::printf("SetMode failed\n"), 1;
    system->ModInit();

    for (EmptyInterface* empty : {&g_studioDataCache, &g_modelCache}) {
        std::fill(std::begin(empty->slots), std::end(empty->slots), reinterpret_cast<void*>(&answerNothing));
        empty->slots[0] = reinterpret_cast<void*>(&connectNothing);
    }
    g_studioDataCache.slots[6] = reinterpret_cast<void*>(&cacheVertexData);
    const HMODULE stock = LoadLibraryExA((bin + "\\studiorender.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!stock) return std::printf("the game's studiorender.dll does not load\n"), 1;
    const auto createStudio = reinterpret_cast<g64ms::CreateInterfaceFn>(GetProcAddress(stock, "CreateInterface"));
    auto* studio = static_cast<sr::IStudioRenderGMod*>(createStudio("VStudioRender025", nullptr));
    check(studio && studio->Connect(&studioFactory) && studio->Init() == INIT_OK, "the game's studiorender.dll connects to our material system");
    if (g_failures) return 1;
    sr::StudioRenderConfig studioConfig = {};
    studioConfig.maxDecalsPerModel = 10;
    studioConfig.drawEntities = 1;
    studioConfig.eyeGlintPixelWidthLodThreshold = 0.0f;
    studioConfig.flags = 0x1 | sr::kConfigFlex | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5);
    studio->UpdateConfig(studioConfig);

    sr::PackLibrary library;
    library.mount(sr::defaultPacks(root));
    std::vector<std::string> paths = library.modelPaths();
    // Evenly over all of them, so that characters with flexes and eyes, props and weapons are in it.
    std::vector<std::string> chosen;
    for (size_t i = 0; i < modelCount && !paths.empty(); ++i) chosen.push_back(paths[i * paths.size() / modelCount]);

    sr::Material* decal = reinterpret_cast<sr::Material*>(system->FindMaterial("decals/blood1_subrect", "Decal textures", true, nullptr));
    size_t next = 0, loaded = 0, drawn = 0, refused = 0, frames = 0, seen = 0;
    std::vector<unsigned char> pixels(static_cast<size_t>(kWidth) * kHeight * 4);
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
        ctx->Viewport(0, 0, kWidth, kHeight);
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
                    header.flags |= kFlexesConverted;
                    model->bones.assign(static_cast<size_t>((std::max)(header.numBones, 1)), {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
                    model->flexes.assign(static_cast<size_t>((std::max)(header.numFlexDesc, 1)), 0.5f);
                    g_models.push_back(std::move(model));
                    Model& placed = *g_models.back();
                    if (!studio->LoadModel(placed.files.mdl.data(), placed.files.vtx.data(), &placed.hardware)) {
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
            ctx->PerspectiveX(70.0f, static_cast<float>(kWidth) / kHeight, 1.0f, 100000.0f);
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
            const auto drawAll = [&](int flags) {
                float* flexes = nullptr;
                float* delayed = nullptr;
                if (header.numFlexDesc > 0) {
                    studio->LockFlexWeights(header.numFlexDesc, &flexes, &delayed);
                    for (int f = 0; f < header.numFlexDesc; ++f) flexes[f] = delayed[f] = 0.5f;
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
        }
        studio->EndFrame();
        if (frames % 8 == 0) {
            ctx->ReadPixels(0, 0, kWidth, kHeight, pixels.data(), IMAGE_FORMAT_RGBA8888);
            for (size_t p = 0; p < pixels.size(); p += 4) {
                if (std::memcmp(&pixels[p], kClear, sizeof kClear) != 0) {
                    ++seen;
                    break;
                }
            }
        }
        while (g_models.size() > kLoadedAtOnce || (next >= chosen.size() && !g_models.empty())) unload(frames % g_models.size());
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
    }
    system->Flush(true);
    std::printf("  %zu frames, %zu models loaded, %zu refused, %zu draws, %zu pictures with something in them\n", frames, loaded, refused, drawn, seen);
    check(loaded > chosen.size() / 4 && drawn > loaded && seen > 0, "models load, draw and unload");
    studio->Shutdown();
    studio->Disconnect();
    std::printf(g_failures ? "stockstudiotest: %d FAILURES\n" : "stockstudiotest: PASSED (0 failures)\n", g_failures);
    return g_failures ? 1 : 0;
}
