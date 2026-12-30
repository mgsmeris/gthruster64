// Load and frame test of materialsystem.dll (obj\matsystem\materialsystem.dll): the DLL is loaded the way the engine loads it,
// every interface is requested by name, the vtables are measured, and frames are drawn through GetRenderContext.
// Usage: matsystemtest <mode> [bin dir]   mode 0 immediate, 1 queued inline, 2 queued threaded (the DLL reads it from the environment).
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "KeyValues.h"
#include "materialsystem/deformations.h"
#include "materialsystem/imesh.h"
#include "materialsystem/imorph.h"
#include "materialsystem/materialsystem_config.h"

#include "color_correction.h"
#include "fs/vpk.h"
#include "game_files.h"
#include "gmod/imaterialsystem.h"
#include "gmod/imaterialvar.h"
#include "gmod/ishader.h"
#include "morph.h"
#include "render/textures/gmod_interfaces.h"
#include "tier0/dbg.h"
#include "test_console.h"
#include "test_files.h"

namespace {

int g_failures = 0;
void check(bool ok, const char* what, const std::string& detail = {}) {
    std::printf("  %s: %s%s%s\n", ok ? "ok  " : "FAIL", what, detail.empty() ? "" : " - ", detail.c_str());
    if (!ok) ++g_failures;
}

// Counts what the console says of a variable registered twice, as the workers' copies of a shader DLL do. The rest is not printed: this
// output is not buffered, and the writes would count in the frame times below.
int g_callbackComplaints = 0;
SpewRetval_t countSpew(SpewType_t type, const tchar* message) {
    g_callbackComplaints += std::strstr(message, "different change callbacks") != nullptr;
    return type == SPEW_ERROR ? SPEW_ABORT : SPEW_CONTINUE;
}

void* engineAndConsoleFactory(const char* name, int* returnCode) {
    if (std::strcmp(name, "VEngineCvar004") != 0) return engineFactory(name, returnCode);
    if (returnCode) *returnCode = 0;
    return gameConsole();
}

using Pixel = std::array<unsigned char, 4>;

void checkPixel(const Pixel& got, const Pixel& want, const char* what) {
    char detail[64];
    std::snprintf(detail, sizeof detail, "%d,%d,%d,%d (want %d,%d,%d,%d)", got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
    check(got == want, what, detail);
}

// The flat material is opaque red; the alpha the unlit shader leaves in the target is not part of the check.
void checkQuad(const Pixel& got, const char* what) {
    checkPixel({got[0], got[1], got[2], 0}, {255, 0, 0, 0}, what);
}



// ---- hardware morphs

// A half float as the accumulator target stores it.
float halfToFloat(uint16_t half) {
    const int exponent = (half >> 10) & 0x1F;
    const float fraction = static_cast<float>(half & 0x3FF);
    const float magnitude = exponent == 0 ? std::ldexp(fraction, -24) : std::ldexp(1.0f + fraction / 1024.0f, exponent - 15);
    return (half & 0x8000) ? -magnitude : magnitude;
}

struct MorphTestVertex {
    int vertex, target;
    float position[3], normal[3], wrinkle;
    unsigned char speed, side;
};

// The studiorender flex reference (sr/flex.cpp accumulateFlexes): a target is active when one of its four weights reaches 0.001, and
// each vertex gets blended * delta with blended = (pair - own) * side / 255 + own, own = speed * (w - delayed) + delayed.
struct MorphReference {
    float position[3] = {}, normal[3] = {}, wrinkle = 0;
};

void referenceFlex(const MorphTestVertex& v, const g64ms::MorphWeight& w, MorphReference& out) {
    constexpr float kActive = 0.001f, kByteToUnit = 0.003921569f;
    const auto negligible = [](float x) { return x > -kActive && x < kActive; };
    if (negligible(w.current) && negligible(w.delayed) && negligible(w.pair) && negligible(w.pairDelayed)) return;
    const float speed = static_cast<float>(v.speed) * kByteToUnit;
    const float own = speed * (w.current - w.delayed) + w.delayed;
    const float pair = speed * (w.pair - w.pairDelayed) + w.pairDelayed;
    const float blended = (pair - own) * static_cast<float>(v.side) * kByteToUnit + own;
    for (int i = 0; i < 3; ++i) {
        out.position[i] += blended * v.position[i];
        out.normal[i] += blended * v.normal[i];
    }
    out.wrinkle += blended * v.wrinkle;
}

constexpr int kMorphFormat = 1 | 2 | 4 | 8 | 16;   // position, normal, wrinkle, speed, side
constexpr float kMorphFixedScale = 1000.0f;

// Repeatable numbers from -1 to 1.
class MorphNumbers {
public:
    float next() {
        seed_ = seed_ * 1664525u + 1013904223u;
        return static_cast<float>((seed_ >> 8) & 0xFFFF) / 65535.0f * 2.0f - 1.0f;
    }

private:
    unsigned seed_ = 12345;
};

struct MorphCase {
    const char* name;
    int vertices, targets;
    int targetsPerVertex;   // each vertex is moved by this many targets, spread over all of them
    int weightSets;
};

std::vector<MorphTestVertex> morphVertices(const MorphCase& test, MorphNumbers& numbers) {
    std::vector<MorphTestVertex> data;
    for (int vertex = 0; vertex < test.vertices; ++vertex)
        for (int k = 0; k < test.targetsPerVertex; ++k) {
            const int target = (vertex + k * (test.targets / test.targetsPerVertex)) % test.targets;
            if ((vertex + target) % 7 == 0) continue;   // gaps split the runs
            data.push_back({vertex, target, {numbers.next() * 4, numbers.next() * 4, numbers.next() * 4}, {numbers.next(), numbers.next(), numbers.next()}, numbers.next(),
                            static_cast<unsigned char>((vertex * 37 + target * 11) & 0xFF), static_cast<unsigned char>((vertex * 91 + target * 5) & 0xFF)});
        }
    return data;
}

// A pose: current, delayed and pair weights that differ, some flexes off and some just below the threshold of an active one.
std::vector<g64ms::MorphWeight> morphPose(int targets, MorphNumbers& numbers) {
    std::vector<g64ms::MorphWeight> weights(static_cast<size_t>(targets));
    for (size_t t = 0; t < weights.size(); ++t) {
        if (t % 5 == 3) continue;
        if (t % 5 == 4) weights[t] = {0.0f, 0.0005f, 0.0f, -0.0005f};
        else weights[t] = {numbers.next(), numbers.next(), numbers.next(), numbers.next()};
    }
    return weights;
}

// Accumulates poses of one morph on the GPU and compares every vertex's deltas with the CPU flex.
void testMorphCase(g64ms::IMaterialSystem* system, g64ms::IMatRenderContext* ctx, const MorphCase& test) {
    constexpr int kFields = 2, kTileVertices = 128 * 256, kFramesToWait = 1000;
    MorphNumbers numbers;
    const std::vector<MorphTestVertex> data = morphVertices(test, numbers);
    ::IMorph* morph = ctx->CreateMorph(kMorphFormat, "g64test");
    check(morph != nullptr, "CreateMorph makes a morph", test.name);
    if (!morph) return;
    morph->Lock(kMorphFixedScale);
    for (const MorphTestVertex& v : data) {
        MorphVertexInfo_t info{};
        info.m_nVertexId = v.vertex;
        info.m_nMorphTargetId = v.target;
        info.m_PositionDelta.Init(v.position[0], v.position[1], v.position[2]);
        info.m_NormalDelta.Init(v.normal[0], v.normal[1], v.normal[2]);
        info.m_flWrinkleDelta = v.wrinkle;
        info.m_flSpeed = static_cast<float>(v.speed) / 255.0f;
        info.m_flSide = static_cast<float>(v.side) / 255.0f;
        morph->AddMorph(info);
    }
    morph->Unlock();

    g64ms::ITexture* accumulator = system->FindTexture("_rt_MorphAccumulator", "RenderTargets", false, 0);
    const int rows = test.vertices > kTileVertices ? 512 : 256;
    const int width = ((test.vertices - 1) / rows + 1) * kFields;
    std::vector<unsigned short> pixels(static_cast<size_t>(width) * static_cast<size_t>(rows) * 4, 0);
    for (int set = 0; set < test.weightSets; ++set) {
        const std::vector<g64ms::MorphWeight> weights = morphPose(test.targets, numbers);
        std::vector<MorphReference> expected(static_cast<size_t>(test.vertices));
        for (const MorphTestVertex& v : data) referenceFlex(v, weights[static_cast<size_t>(v.target)], expected[static_cast<size_t>(v.vertex)]);
        float worst = 0.0f;
        int bad = 0;
        const auto compare = [&]() {
            worst = 0.0f;
            bad = 0;
            for (int vertex = 0; vertex < test.vertices; ++vertex) {
                const MorphReference& want = expected[static_cast<size_t>(vertex)];
                const size_t texel = (static_cast<size_t>(vertex % rows) * static_cast<size_t>(width) + static_cast<size_t>(vertex / rows * kFields)) * 4;
                const float wants[7] = {want.position[0], want.position[1], want.position[2], want.wrinkle, want.normal[0], want.normal[1], want.normal[2]};
                for (size_t k = 0; k < 7; ++k) {
                    const float error = std::fabs(halfToFloat(pixels[texel + k]) - wants[k]);
                    worst = (std::max)(worst, error);
                    if (!(error <= 0.02f + 0.004f * std::fabs(wants[k]))) ++bad;
                }
            }
        };
        // The pipelines compile and the textures upload in the background; a pass before they are ready draws with stand-ins.
        // The pass is repeated until it matches.
        int frames = 0;
        for (; frames < kFramesToWait; ++frames) {
            system->BeginFrame(0.015f);
            ctx->BeginRender();
            ctx->BindMorph(morph);
            ctx->BeginMorphAccumulation();
            ctx->AccumulateMorph(morph, test.targets, reinterpret_cast<const MorphWeight_t*>(weights.data()));
            ctx->EndMorphAccumulation();
            if (frames == 0 && set == 0) {
                Vector2D coord;
                int accumulatorWidth = 0, accumulatorHeight = 0;
                ctx->SetRenderTarget(accumulator);
                ctx->GetRenderTargetDimensions(accumulatorWidth, accumulatorHeight);
                ctx->SetRenderTarget(nullptr);
                const int last = test.vertices - 1;
                check(accumulatorWidth == 512 && accumulatorHeight == 512, "the accumulator holds four tiles in a window of any size", test.name);
                check(ctx->GetMorphAccumulatorTexCoord(&coord, morph, last) && std::fabs(coord.x - (static_cast<float>(last / rows * kFields) + 0.5f) / 512.0f) < 1e-6f &&
                          std::fabs(coord.y - (static_cast<float>(last % rows) + 0.5f) / 512.0f) < 1e-6f,
                      "GetMorphAccumulatorTexCoord gives the vertex's texel centre in the first tile", test.name);
            }
            ctx->SetRenderTarget(accumulator);
            ctx->ReadPixels(0, 0, width, rows, reinterpret_cast<unsigned char*>(pixels.data()), IMAGE_FORMAT_RGBA16161616F);
            ctx->SetRenderTarget(nullptr);
            ctx->BindMorph(nullptr);
            ctx->EndRender();
            system->EndFrame();
            system->SwapBuffers();
            compare();
            if (bad == 0) break;
            Sleep(5);
        }
        char detail[128];
        std::snprintf(detail, sizeof detail, "%s, pose %d: worst error %.5f, %d channels off, after %d frames", test.name, set, worst, bad, frames);
        check(bad == 0, "the accumulated vertex deltas match the CPU flex reference", detail);
        if (bad) break;
    }
    ctx->DestroyMorph(morph);
}

void testMorphs(g64ms::IMaterialSystem* system, g64ms::IMatRenderContext* ctx) {
    check(ctx->CreateMorph(0, "bad") == nullptr, "CreateMorph refuses format 0");
    constexpr MorphCase kCases[] = {
        {"300 vertices, 3 flexes", 300, 3, 3, 40},
        {"5000 vertices, 96 flexes", 5000, 96, 12, 40},
        {"as many flexes as the weight texture holds", 2048, 2048, 8, 10},
        {"a full tile", 32768, 16, 4, 4},
        {"more vertices than a tile holds", 65536, 16, 4, 4},
    };
    for (const MorphCase& test : kCases) testMorphCase(system, ctx, test);
}

// Consecutive vtable entries that point into an executable section of `module`.
int measureVtable(HMODULE module, void* object) {
    auto* base = reinterpret_cast<const unsigned char*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
    const auto isCode = [&](uintptr_t address) {
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            const uintptr_t begin = reinterpret_cast<uintptr_t>(base) + sections[i].VirtualAddress;
            if ((sections[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) && address >= begin && address < begin + sections[i].Misc.VirtualSize) return true;
        }
        return false;
    };
    const auto* table = *reinterpret_cast<void* const* const*>(object);
    int count = 0;
    while (isCode(reinterpret_cast<uintptr_t>(table[count]))) ++count;
    return count;
}

// ---- settings changed in game

// The longest a settings change may hold the game thread, beyond what a frame costs anyway.
constexpr double kChangeBudgetMs = 50.0;

double nowMs() {
    static const double ticksPerMs = [] {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        return static_cast<double>(frequency.QuadPart) / 1000.0;
    }();
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return static_cast<double>(counter.QuadPart) / ticksPerMs;
}

// Wall and floor materials of the HL2 packs, so that a change works on a set of the size a map holds.
std::vector<std::string> gameWallMaterials() {
    std::vector<std::string> names;
    for (const char* pattern : {"brick/brickwall%03d%c", "brick/brickfloor%03d%c", "concrete/concretewall%03d%c", "concrete/concretefloor%03d%c",
                                "concrete/concreteceiling%03d%c", "metal/metalwall%03d%c", "metal/metalfloor%03d%c", "metal/metaldoor%03d%c",
                                "wood/woodwall%03d%c", "wood/woodfloor%03d%c", "plaster/plasterwall%03d%c", "tile/tilefloor%03d%c", "tile/tilewall%03d%c",
                                "stone/stonewall%03d%c", "stone/stonefloor%03d%c", "nature/rockwall%03d%c"})
        for (int number = 1; number <= 99; ++number)
            for (char letter = 'a'; letter <= 'f'; ++letter) {
                char name[64];
                std::snprintf(name, sizeof name, pattern, number, letter);
                if (g_files.SizeByName(("materials/" + std::string(name) + ".vmt").c_str(), nullptr)) names.push_back(name);
            }
    return names;
}

// The width the material's base texture has on the GPU now; 0 without one.
int baseTextureWidth(g64ms::IMaterial* material) {
    bool found = false;
    g64ms::IMaterialVar* var = material->FindVar("$basetexture", &found, false);
    if (!found || var->type() != g64ms::MATERIAL_VAR_TYPE_TEXTURE || !var->GetTextureValue()) return 0;
    return reinterpret_cast<g64tex::gmod::ITexture*>(var->GetTextureValue())->GetActualWidth();
}

// What the shader made of a material, as text: two equal ones draw the same.
std::string stateOf(g64ms::IMaterial* material) {
    std::string state = std::string(material->GetShaderName()) + (material->IsTranslucent() ? " translucent " : " opaque ") +
                        std::to_string(material->GetVertexFormat());
    g64ms::IMaterialVar** params = material->GetShaderParams();
    for (int i = 0; i < material->ShaderParamCount(); ++i)
        state += std::string("\n") + params[i]->GetName() + " " + std::to_string(static_cast<int>(params[i]->type())) + " " +
                 (params[i]->IsDefined() ? params[i]->GetStringValue() : "undefined");
    return state;
}

struct SettingChange {
    const char* what;
    void (*change)(MaterialSystem_Config_t& config);
    bool atOnce = false;    // every material changes within the call, which has no budget
};

void toggle(MaterialSystem_Config_t& config, unsigned flag) { config.SetFlag(flag, (config.m_Flags & flag) == 0); }

// What the Video and Advanced video options pages change, as the engine hands it to OverrideConfig. Each is applied and then taken back.
const SettingChange kSettingChanges[] = {
    {"texture detail (mat_picmip +2)", [](MaterialSystem_Config_t& c) { c.skipMipLevels += 2; }},
    {"filtering mode (mat_forceaniso 16)", [](MaterialSystem_Config_t& c) { c.m_nForceAnisotropicLevel = 16; }},
    {"filtering mode (mat_trilinear)", [](MaterialSystem_Config_t& c) { toggle(c, MATSYS_VIDCFG_FLAGS_FORCE_TRILINEAR); }},
    {"HDR (mat_hdr_level)", [](MaterialSystem_Config_t& c) { toggle(c, MATSYS_VIDCFG_FLAGS_ENABLE_HDR); }, true},
    {"shader detail (mat_reducefillrate)", [](MaterialSystem_Config_t& c) { toggle(c, MATSYS_VIDCFG_FLAGS_REDUCE_FILLRATE); }},
    {"specularity (mat_specular)", [](MaterialSystem_Config_t& c) { toggle(c, MATSYS_VIDCFG_FLAGS_DISABLE_SPECULAR); }},
    {"bump mapping (mat_bumpmap)", [](MaterialSystem_Config_t& c) { toggle(c, MATSYS_VIDCFG_FLAGS_DISABLE_BUMPMAP); }},
    {"antialiasing (mat_antialias 4)", [](MaterialSystem_Config_t& c) { c.m_nAASamples = 4; }},
    {"wait for vertical sync (mat_vsync)", [](MaterialSystem_Config_t& c) { toggle(c, MATSYS_VIDCFG_FLAGS_NO_WAIT_FOR_VSYNC); }},
    {"motion blur (mat_motion_blur_enabled)", [](MaterialSystem_Config_t& c) { c.m_bMotionBlur = !c.m_bMotionBlur; }},
    {"resolution (640x480 to 800x600)", [](MaterialSystem_Config_t& c) {
         c.m_VideoMode.m_Width = 800;
         c.m_VideoMode.m_Height = 600;
     }},
};

}   // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) return std::printf("usage: matsystemtest <0|1|2> [bin dir]\n"), 2;
    const std::string mode = argv[1];
    const std::string bin = argc > 2 ? argv[2] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
    std::string root = bin.substr(0, bin.rfind('\\'));
    root = root.substr(0, root.rfind('\\'));
    root += "\\";
    std::printf("matsystemtest: materialsystem.dll in mode %s\n", mode.c_str());
    SetEnvironmentVariableA("G64_MATSYS_MODE", mode.c_str());
    // the D3D12 validation layer runs under the test, with GPU-based validation unless the caller set it; its messages go to stderr
    if (!GetEnvironmentVariableA("SA12_DEBUG", nullptr, 0)) SetEnvironmentVariableA("SA12_DEBUG", "1");
    if (!GetEnvironmentVariableA("SA12_GPUVAL", nullptr, 0)) SetEnvironmentVariableA("SA12_GPUVAL", "1");
    SetEnvironmentVariableA("SA12_SYNC_SHADERS", "1");   // draw with every shader, not around the ones still compiling
    SetEnvironmentVariableA("G64_SHADER_DLL_DIR", bin.c_str());
    SetEnvironmentVariableA("G64_GAME_ROOT", root.substr(0, root.size() - 1).c_str());
    if (!g_files.mount(root)) return std::printf("game packs not found under %s\n", root.c_str()), 1;

    std::printf("load\n");
    const HMODULE dll = LoadLibraryA("obj\\matsystem\\materialsystem.dll");
    check(dll != nullptr, "materialsystem.dll loads");
    if (!dll) return 1;
    const auto createInterface = reinterpret_cast<g64ms::CreateInterfaceFn>(GetProcAddress(dll, "CreateInterface"));
    check(createInterface != nullptr, "CreateInterface is exported");
    check(GetProcAddress(dll, "cvar") != nullptr, "the data export cvar exists");
    const auto* tested = reinterpret_cast<const char*>(GetProcAddress(dll, "G64TestedBuilds"));
    check(tested && std::strstr(tested, " bin\\win64\\materialsystem.dll\n"), "G64TestedBuilds lists the stock materialsystem.dll");
    check(GetProcAddress(dll, "G64CoreGet") == nullptr, "the front carries no copy of the core");
    if (!createInterface) return 1;

    auto* system = static_cast<g64ms::IMaterialSystem*>(createInterface("VMaterialSystem080", nullptr));
    auto* stub = static_cast<g64ms::IMaterialSystemStub*>(createInterface("VMaterialSystemStub001", nullptr));
    check(system && stub && createInterface("MaterialSystemHardwareConfig012", nullptr) && createInterface("VMaterialSystemConfig002", nullptr),
          "VMaterialSystem080, VMaterialSystemStub001, MaterialSystemHardwareConfig012 and VMaterialSystemConfig002 are served");
    check(createInterface("NoSuchInterface", nullptr) == nullptr, "an unknown name gives null");
    if (!system) return 1;
    // The front only forwards: the objects and their vtables are g64render.dll's, which the first request loaded.
    const HMODULE renderDll = GetModuleHandleA("g64render.dll");
    check(renderDll != nullptr, "the front loaded g64render.dll");
    check(renderDll && GetProcAddress(renderDll, "G64CoreGet") == nullptr && GetModuleHandleA("gthruster64_core.dll") != nullptr,
          "the renderer uses gthruster64_core.dll and carries no scheduler of its own");
    if (!renderDll) return 1;
    const int systemSlots = measureVtable(renderDll, system);
    const int stubSlots = measureVtable(renderDll, stub);
    check(systemSlots == g64ms::kMaterialSystemSlotCount + g64ms::kMaterialSystemInternalSlotCount, "the material system has 146 slots (129 + 17 internal)",
          std::to_string(systemSlots));
    check(stubSlots == g64ms::kMaterialSystemSlotCount + 1, "the stub has 130 slots", std::to_string(stubSlots));

    std::printf("connect and init\n");
    using SetSpew = void (*)(SpewOutputFunc_t);
    if (const auto setSpew = reinterpret_cast<SetSpew>(GetProcAddress(GetModuleHandleA("tier0.dll"), "SpewOutputFunc"))) setSpew(&countSpew);
    check(gameConsole() && system->Connect(&engineAndConsoleFactory), "Connect with the engine factory");
    check(static_cast<::IAppSystem*>(system)->Init() == INIT_OK, "Init");

    std::printf("device\n");
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"matsystemtest";
    RegisterClassW(&wc);
    HWND window = CreateWindowExW(0, L"matsystemtest", L"matsystemtest", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
    // The engine reads the console into the configuration before there is a device, and gives SetMode a copy of the result, which goes
    // back into the console: the shadow map bias in effect is the console's from the start.
    auto* consoleConfig = static_cast<const MaterialSystem_Config_t*>(createInterface("VMaterialSystemConfig002", nullptr));
    const auto shadowBias = [&] { return consoleConfig->m_SlopeScaleDepthBias_ShadowMap == 2.0f && consoleConfig->m_DepthBias_ShadowMap == 0.0001f; };
    system->UpdateConfig(false);
    check(shadowBias(), "UpdateConfig before SetMode reads the console");
    MaterialSystem_Config_t config = *consoleConfig;
    config.m_VideoMode.m_Width = 640;
    config.m_VideoMode.m_Height = 480;
    config.SetFlag(MATSYS_VIDCFG_FLAGS_WINDOWED, true);
    config.m_bShadowDepthTexture = true;   // as the engine's copy holds it after the first UpdateConfig read r_flashlightdepthtexture
    check(system->SetMode(window, config), "SetMode creates the device and the render backend");
    system->UpdateConfig(false);
    check(shadowBias(), "SetMode leaves the console's shadow map bias as it was");
    system->ModInit();
    check(system->ShaderCount() > 0, "ModInit loaded the stock shader DLL", std::to_string(system->ShaderCount()) + " shaders");
    int width = 0, height = 0;
    system->GetBackBufferDimensions(width, height);
    check(width == 640 && height == 480, "back buffer size", std::to_string(width) + "x" + std::to_string(height));

    std::printf("frames\n");
    g64ms::IMaterial* material = system->FindMaterial("g64test/unlit2", "Other textures", true, nullptr);
    check(material && !material->IsErrorMaterial(), "FindMaterial reads a material through the engine file system");
    g64ms::ITexture* target = system->CreateNamedRenderTargetTextureEx("_rt_matsystemtest", 256, 256, RT_SIZE_NO_CHANGE, IMAGE_FORMAT_RGBA8888);
    check(target != nullptr, "CreateNamedRenderTargetTextureEx");
    check(system->GetRenderContext() != nullptr, "GetRenderContext");

    constexpr int kFrames = 40;
    for (int frame = 0; frame < kFrames; ++frame) {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        ctx->Viewport(0, 0, 256, 256);
        ctx->ClearColor4ub(10, 20, 30, 255);
        ctx->ClearBuffers(true, true, false);
        ctx->DrawScreenSpaceQuad(material);
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
    }
    system->Flush(true);
    check(true, "40 frames of BeginFrame, draw, EndFrame, SwapBuffers");

    std::printf("occlusion queries\n");
    {
        // As stock's COcclusionQueryMgr: a read never waits and answers the last result back, -1 before the first one.
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        OcclusionQueryObjectHandle_t query = ctx->CreateOcclusionQueryObject();
        check(query != nullptr, "CreateOcclusionQueryObject gives a handle");
        check(ctx->OcclusionQuery_GetNumPixelsRendered(query) == -1, "a query never issued reads -1");
        int pixels = -1, frames = 0;
        // Draws are left out while a worker makes their pipeline, which takes longer than a few frames on a busy machine.
        const ULONGLONG start = GetTickCount64();
        for (; frames < 12 || (pixels == 0 && GetTickCount64() - start < 5000); ++frames) {
            system->BeginFrame(0.015f);
            ctx = system->GetRenderContext();
            ctx->BeginRender();
            ctx->SetRenderTarget(target);
            ctx->Viewport(0, 0, 64, 32);
            ctx->BeginOcclusionQueryDrawing(query);
            ctx->DrawScreenSpaceQuad(material);
            ctx->EndOcclusionQueryDrawing(query);
            pixels = ctx->OcclusionQuery_GetNumPixelsRendered(query);
            ctx->SetRenderTarget(nullptr);
            ctx->EndRender();
            system->EndFrame();
            system->SwapBuffers();
        }
        system->Flush(true);
        check(pixels == 64 * 32, "a few frames later the query reads the pixels of its quad", std::to_string(pixels) + " after " + std::to_string(frames) + " frames, " + std::to_string(GetTickCount64() - start) + " ms");
        ctx = system->GetRenderContext();
        ctx->ResetOcclusionQueryObject(query);
        // The reset runs where the context executes; ReadPixels waits for the render thread to get there.
        unsigned char pixel[4] = {};
        ctx->ReadPixels(0, 0, 1, 1, pixel, IMAGE_FORMAT_RGBA8888);
        check(ctx->OcclusionQuery_GetNumPixelsRendered(query) == -1, "ResetOcclusionQueryObject forgets the result");
        ctx->DestroyOcclusionQueryObject(query);
        system->Flush(true);
    }
    std::printf("flashlight shadow map\n");
    {
        // As the client's CClientShadowMgr::InitDepthTextureShadows: a null-format dummy as the colour target and a depth-format
        // target as the depth buffer, both without a depth buffer of their own. A draw covers the whole map: the occlusion query
        // counts every pixel of it (a dummy that sa12 took for a 4x4 stand-in clipped the draw to 16).
        auto* gameConfig = static_cast<const MaterialSystem_Config_t*>(createInterface("VMaterialSystemConfig002", nullptr));
        system->UpdateConfig(false);
        check(gameConfig && gameConfig->m_bShadowDepthTexture, "SetMode writes ShadowDepthTexture to r_flashlightdepthtexture and UpdateConfig reads it back");
        constexpr int kMapSize = 256;   // fits the 640x480 back buffer, which an offscreen target may not exceed
        g64ms::ITexture* dummy = system->CreateNamedRenderTargetTextureEx("_rt_ShadowDummy", kMapSize, kMapSize, RT_SIZE_OFFSCREEN,
                                                                          system->GetNullTextureFormat(), MATERIAL_RT_DEPTH_NONE);
        g64ms::ITexture* depthMap = system->CreateNamedRenderTargetTextureEx("_rt_ShadowDepthTexture_0", kMapSize, kMapSize, RT_SIZE_OFFSCREEN,
                                                                             system->GetShadowDepthTextureFormat(), MATERIAL_RT_DEPTH_NONE);
        check(dummy && depthMap, "the shadow dummy and the shadow depth map are made");
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        OcclusionQueryObjectHandle_t query = ctx->CreateOcclusionQueryObject();
        int pixels = -1;
        for (int frame = 0; dummy && depthMap && frame < 12; ++frame) {
            system->BeginFrame(0.015f);
            ctx = system->GetRenderContext();
            ctx->BeginRender();
            ctx->PushRenderTargetAndViewport(dummy, depthMap, 0, 0, kMapSize, kMapSize);
            ctx->ClearBuffers(false, true, false);
            ctx->BeginOcclusionQueryDrawing(query);
            ctx->DrawScreenSpaceQuad(material);
            ctx->EndOcclusionQueryDrawing(query);
            pixels = ctx->OcclusionQuery_GetNumPixelsRendered(query);
            ctx->PopRenderTargetAndViewport();
            ctx->EndRender();
            system->EndFrame();
            system->SwapBuffers();
        }
        system->Flush(true);
        check(pixels == kMapSize * kMapSize, "a draw into the shadow depth map covers all of it", std::to_string(pixels));
        // The game files of the standard textures TEXTURE_SHADOW_NOISE_2D (the flashlight's shadow filter rotations) and
        // TEXTURE_IDENTITY_LIGHTWARP, which BindStandardTexture loads by name.
        for (const char* name : {"engine/NormalizedRandomDirections2D", "dev/IdentityLightWarp"}) {
            auto* texture = reinterpret_cast<g64tex::gmod::ITexture*>(system->FindTexture(name, "Other textures", false, 0));
            check(texture && !texture->IsError(), "a standard texture's game file loads", name);
        }
        ctx = system->GetRenderContext();
        ctx->DestroyOcclusionQueryObject(query);
        system->Flush(true);
    }
    std::printf("uncache while frames are queued\n");
    // The render thread may still be drawing a frame with a material when the game thread drops the material's shader state.
    for (int frame = 0; frame < kFrames; ++frame) {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->DrawScreenSpaceQuad(material);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
        system->UncacheAllMaterials();
        system->CacheUsedMaterials();
    }
    system->Flush(true);
    check(true, "40 frames drawn while the material is uncached after every frame");


    std::printf("questions to an uncached material\n");
    {
        // Stock's FindVar, FindVarFast, GetShaderName and IsTwoSided build the variables first, and IsAlphaTested the shader state too.
        // The materials are uncached right after they were asked for, so that load jobs nobody started are taken back, and once more loaded.
        const auto countRight = [&](const std::array<g64ms::IMaterial*, kTintCount>& tints) {
            int right = 0, names = 0;
            for (g64ms::IMaterial* tint : tints) {
                bool found = false;
                unsigned int token = 0;
                const bool named = std::strcmp(tint->GetShaderName(), "UnlitGeneric") == 0;
                names += named;
                system->UncacheAllMaterials();
                const bool fast = tint->FindVarFast("$color", &token) != nullptr;
                system->UncacheAllMaterials();
                const g64ms::IMaterialVar* colour = tint->FindVar("$color", &found, false);
                if (named && fast && found && colour->type() == g64ms::MATERIAL_VAR_TYPE_VECTOR) ++right;
            }
            return std::pair(right, std::to_string(right) + " of " + std::to_string(kTintCount) + ", " + std::to_string(names) + " with the shader's name");
        };
        std::array<g64ms::IMaterial*, kTintCount> tints{};
        for (int tint = 0; tint < kTintCount; ++tint) {
            tints[static_cast<size_t>(tint)] = system->FindMaterial(("g64test/tint" + std::to_string(tint)).c_str(), "Other textures", true, nullptr);
            system->UncacheAllMaterials();
        }
        const auto [unread, unreadCounts] = countRight(tints);
        check(unread == kTintCount, "materials whose load was taken back answer with their shader and variables", unreadCounts);
        for (g64ms::IMaterial* tint : tints) tint->IsTranslucent();
        system->UncacheAllMaterials();
        const auto [uncached, uncachedCounts] = countRight(tints);
        check(uncached == kTintCount, "and so do loaded ones after UncacheAllMaterials", uncachedCounts);
        g64ms::IMaterial* culled = system->FindMaterial("g64test/twosided", "Other textures", true, nullptr);
        system->UncacheAllMaterials();
        check(culled->IsTwoSided(), "IsTwoSided reads the flag of an uncached material");
        system->UncacheAllMaterials();
        check(culled->IsAlphaTested(), "and IsAlphaTested");
        // Stock's IsTranslucent (0x10070) loads the material first as well: its answer without the shader's state would be no.
        g64ms::IMaterial* glass = system->FindMaterial("models/props_c17/frostedglass_01a", "Model textures", true, nullptr);
        system->UncacheAllMaterials();
        const auto askedAt = std::chrono::steady_clock::now();
        const bool translucent = glass->IsTranslucent();
        const double firstMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - askedAt).count();
        check(!glass->IsErrorMaterial() && translucent, "and IsTranslucent loads the material before it answers", std::to_string(firstMs) + " ms");
        system->CacheUsedMaterials();
    }

    std::printf("unused materials\n");
    {
        // Stock's UncacheUnusedMaterials uncaches every material nobody holds and drops its variables; its argument only says whether
        // the shader states of the others are made again. A material somebody holds stays loaded.
        g64ms::IMaterial* heldTint = system->FindMaterial("g64test/tint1", "Other textures", true, nullptr);
        g64ms::IMaterial* freeTint = system->FindMaterial("g64test/tint2", "Other textures", true, nullptr);
        const auto* freeInternal = static_cast<const g64ms::IMaterialInternal*>(freeTint);
        heldTint->IncrementReferenceCount();
        for (const bool recompute : {false, true}) {
            heldTint->IsTranslucent();
            freeTint->IsTranslucent();
            const bool loaded = heldTint->IsPrecached() && freeTint->IsPrecached() && freeInternal->GetReferenceCount() == 0;
            system->UncacheUnusedMaterials(recompute);
            check(loaded && heldTint->IsPrecached(), "UncacheUnusedMaterials leaves a material somebody holds loaded", recompute ? "states made again" : "states kept");
            check(loaded && !freeTint->IsPrecached() && !freeInternal->IsPrecachedVars(), "and drops the variables of one nobody holds", recompute ? "states made again" : "states kept");
        }
        bool found = false;
        const g64ms::IMaterialVar* colour = freeTint->FindVar("$color", &found, false);
        check(found && colour->type() == g64ms::MATERIAL_VAR_TYPE_VECTOR && !freeTint->IsErrorMaterial(), "which reads its file again at its next use");
        heldTint->DecrementReferenceCount();

        // Stock's Bind keeps the proxy data for GetCurrentProxy, which the game's studiorender reads to bind an eye's material again.
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        int entity = 0;
        ctx->Bind(heldTint, &entity);
        const bool kept = ctx->GetCurrentProxy() == &entity;
        ctx->Bind(heldTint, nullptr);
        check(kept && ctx->GetCurrentProxy() == nullptr, "GetCurrentProxy gives the proxy data of the last Bind");
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
        system->Flush(true);
    }

    std::printf("KeyValues materials\n");
    {
        // The tree the way client.dll builds one for CreateMaterial: shader name as the root, keys under it.
        const auto makeTree = [](const char* texture, const char* shader = "UnlitGeneric") {
            auto* tree = new ::KeyValues(shader);
            tree->SetString("$basetexture", texture);
            tree->SetInt("$nocull", 1);
            tree->SetFloat("$alpha", 0.5f);
            return reinterpret_cast<g64ms::KeyValues*>(tree);
        };
        g64ms::IMaterial* fromTree = system->CreateMaterial("g64test/kvmaterial", makeTree(kReferenceTextures[2]));
        check(fromTree && !fromTree->IsErrorMaterial(), "CreateMaterial from a KeyValues tree gives a material");
        check(fromTree && refs(fromTree) == 1, "CreateMaterial raises the reference count once");
        check(fromTree && material && std::strcmp(fromTree->GetShaderName(), material->GetShaderName()) == 0, "the tree's material uses the same shader as the .vmt one",
              fromTree && material ? std::string(fromTree->GetShaderName()) + " and " + material->GetShaderName() : "");
        bool found = false;
        g64ms::IMaterialVar* texture = fromTree ? fromTree->FindVar("$basetexture", &found, false) : nullptr;
        g64ms::IMaterialVar* reference = material ? material->FindVar("$basetexture", &found, false) : nullptr;
        check(texture && std::strcmp(texture->GetStringValue(), kReferenceTextures[2]) == 0, "$basetexture of the tree's material holds the texture name the tree gave");
        check(reference != nullptr, "the .vmt's material has a $basetexture");
        g64ms::IMaterialVar* alpha = fromTree ? fromTree->FindVar("$alpha", &found, false) : nullptr;
        check(alpha && alpha->GetFloatValueInternal() > 0.49f && alpha->GetFloatValueInternal() < 0.51f, "a float key keeps its value");
        check(fromTree && fromTree->GetMaterialVarFlag((1 << 13) /* MATERIAL_VAR_NOCULL */), "an int key sets the flag");
        check(fromTree && fromTree->GetNumPasses() == material->GetNumPasses(), "both materials have the same pass count");
        g64ms::IMaterial* again = system->FindProceduralMaterial("g64test/kvmaterial", "Other textures", makeTree(kReferenceTextures[0]));
        check(again == fromTree, "FindProceduralMaterial of an existing manual material returns it");
        check(again && refs(again) == 1, "and does not raise its reference count");
        g64ms::IMaterial* procedural = system->FindProceduralMaterial("g64test/kvprocedural", "Other textures", makeTree(kReferenceTextures[1]));
        check(procedural && !procedural->IsErrorMaterial() && procedural != fromTree, "FindProceduralMaterial makes a new material for a new name");
        check(procedural && refs(procedural) == 0, "a procedural material starts without a reference");
        for (int frame = 0; frame < 5; ++frame) {
            system->BeginFrame(0.015f);
            g64ms::IMatRenderContext* ctx = system->GetRenderContext();
            ctx->BeginRender();
            ctx->DrawScreenSpaceQuad(fromTree);
            ctx->DrawScreenSpaceQuad(procedural);
            ctx->EndRender();
            system->EndFrame();
            system->SwapBuffers();
        }
        system->Flush(true);
        check(true, "materials made from trees draw");

        // Both draws are recorded before the first is replayed, so the shader's cache of the material must go by the variables each has.
        // LightmappedGeneric is a shader that uses its cache until it hears of a change.
        g64ms::IMaterial* changing = system->CreateMaterial("g64test/kvchanging", makeTree("vgui/white", "LightmappedGeneric"));
        g64ms::IMaterialVar* changed = changing->FindVar("$basetexture", &found, false);
        changing->FindVar("$alpha", &found, false)->SetFloatValue(1.0f);
        changing->FindVar("$color", &found, false)->SetVecValue3(0.2f, 0.2f, 0.2f);   // the lightmap is bright: neither may be clipped
        std::array<Pixel, 2> halves = {};
        for (int frame = 0; frame < 20; ++frame) {
            system->BeginFrame(0.015f);
            g64ms::IMatRenderContext* ctx = system->GetRenderContext();
            ctx->BeginRender();
            ctx->SetRenderTarget(target);
            for (int half = 0; half < 2; ++half) {
                changed->SetTextureValue(system->FindTexture(half ? kReferenceTextures[0] : "vgui/white", "Other textures", true, 0));
                ctx->Viewport(half * 128, 0, 128, 256);
                ctx->DrawScreenSpaceQuad(changing);
            }
            for (int half = 0; half < 2; ++half) ctx->ReadPixels(half * 128 + 64, 128, 1, 1, halves[static_cast<size_t>(half)].data(), IMAGE_FORMAT_RGBA8888);
            ctx->SetRenderTarget(nullptr);
            ctx->EndRender();
            system->EndFrame();
            system->SwapBuffers();
            Sleep(5);
        }
        system->Flush(true);
        const auto shown = [](const Pixel& p) { return std::to_string(p[0]) + "," + std::to_string(p[1]) + "," + std::to_string(p[2]); };
        check(halves[0][2] > halves[1][2] + 20, "a material whose texture changes between two draws shows the first texture, then the second", shown(halves[0]) + " and " + shown(halves[1]));
        // RecomputeStateSnapshots between draws of one frame: each draw blends as the material did when it was drawn.
        g64ms::IMaterial* blending = system->CreateMaterial("g64test/kvblending", makeTree("vgui/white", "UnlitGeneric"));
        blending->FindVar("$color", &found, false)->SetVecValue3(0.2f, 0.2f, 0.2f);
        constexpr int kStrips = 4, kStripWidth = 256 / kStrips;
        std::array<Pixel, kStrips> strips = {};
        for (int frame = 0; frame < 20; ++frame) {
            system->BeginFrame(0.015f);
            g64ms::IMatRenderContext* ctx = system->GetRenderContext();
            ctx->BeginRender();
            ctx->SetRenderTarget(target);
            ctx->Viewport(0, 0, 256, 256);
            ctx->ClearColor4ub(40, 60, 80, 255);
            ctx->ClearBuffers(true, true, false);
            for (int strip = 0; strip < kStrips; ++strip) {
                blending->SetMaterialVarFlag(MATERIAL_VAR_ADDITIVE, strip % 2 != 0);
                blending->RecomputeStateSnapshots();
                ctx->Viewport(strip * kStripWidth, 0, kStripWidth, 256);
                ctx->DrawScreenSpaceQuad(blending);
            }
            for (int strip = 0; strip < kStrips; ++strip)
                ctx->ReadPixels(strip * kStripWidth + kStripWidth / 2, 128, 1, 1, strips[static_cast<size_t>(strip)].data(), IMAGE_FORMAT_RGBA8888);
            ctx->SetRenderTarget(nullptr);
            ctx->EndRender();
            system->EndFrame();
            system->SwapBuffers();
            Sleep(5);
        }
        system->Flush(true);
        const std::string seen = shown(strips[0]) + " | " + shown(strips[1]) + " | " + shown(strips[2]) + " | " + shown(strips[3]);
        check(strips[0] == strips[2] && strips[1] == strips[3], "a state remade between two draws leaves the draw before it alone", seen);
        check(strips[1][0] > strips[0][0] + 5 && strips[1][2] > strips[0][2] + 10, "the draws after a remade state blend with it", seen);

        // Refresh and RefreshPreservingMaterialVars between draws of one frame: the first gives the material new variables, the second a new
        // state. Each draw looks as the material did when it was drawn, the last one too, whatever the material becomes after it.
        {
            std::array<Pixel, kStrips> refreshed = {};
            for (int frame = 0; frame < 20; ++frame) {
                system->BeginFrame(0.015f);
                g64ms::IMatRenderContext* ctx = system->GetRenderContext();
                ctx->BeginRender();
                ctx->SetRenderTarget(target);
                ctx->Viewport(0, 0, 256, 256);
                ctx->ClearColor4ub(40, 60, 80, 255);
                ctx->ClearBuffers(true, true, false);
                for (int strip = 0; strip < kStrips; ++strip) {
                    if (strip % 2 == 0) {
                        blending->Refresh();
                        blending->FindVar("$color", &found, false)->SetVecValue3(0.2f, 0.2f, 0.2f);
                    } else {
                        blending->SetMaterialVarFlag(MATERIAL_VAR_ADDITIVE, true);
                        blending->RefreshPreservingMaterialVars();
                    }
                    ctx->Viewport(strip * kStripWidth, 0, kStripWidth, 256);
                    ctx->DrawScreenSpaceQuad(blending);
                }
                blending->Refresh();
                for (int strip = 0; strip < kStrips; ++strip)
                    ctx->ReadPixels(strip * kStripWidth + kStripWidth / 2, 128, 1, 1, refreshed[static_cast<size_t>(strip)].data(), IMAGE_FORMAT_RGBA8888);
                ctx->SetRenderTarget(nullptr);
                ctx->EndRender();
                system->EndFrame();
                system->SwapBuffers();
                Sleep(5);
            }
            system->Flush(true);
            check(refreshed == strips, "a material refreshed between two draws leaves the draw before it alone",
                  shown(refreshed[0]) + " | " + shown(refreshed[1]) + " | " + shown(refreshed[2]) + " | " + shown(refreshed[3]));
            blending->FindVar("$color", &found, false)->SetVecValue3(0.2f, 0.2f, 0.2f);
        }

        // As a script does: the material is bound, changed and made again, then drawn without another bind. The change gives it another
        // vertex layout.
        {
            blending->SetMaterialVarFlag(MATERIAL_VAR_ADDITIVE, false);
            const auto drawBound = [](IMesh& mesh) {
                constexpr float kCorners[4][2] = {{-1, -1}, {-1, 1}, {1, 1}, {1, -1}};
                constexpr unsigned short kIndices[6] = {0, 1, 2, 0, 2, 3};
                MeshDesc_t desc;
                mesh.SetPrimitiveType(MATERIAL_TRIANGLES);
                mesh.LockMesh(4, 6, desc);
                for (int corner = 0; corner < 4; ++corner) {
                    const auto at = [&](void* first, int stride) { return static_cast<uint8_t*>(first) + static_cast<size_t>(corner) * stride; };
                    const float position[3] = {kCorners[corner][0], kCorners[corner][1], 0.5f}, uv[2] = {0.5f, 0.5f};
                    std::memcpy(at(desc.m_pPosition, desc.m_VertexSize_Position), position, sizeof position);
                    if (desc.m_VertexSize_TexCoord[0]) std::memcpy(at(desc.m_pTexCoord[0], desc.m_VertexSize_TexCoord[0]), uv, sizeof uv);
                    if (desc.m_VertexSize_Color) std::memset(at(desc.m_pColor, desc.m_VertexSize_Color), 0x40, 4);
                }
                for (int i = 0; i < 6; ++i) desc.m_pIndices[i] = static_cast<unsigned short>(kIndices[i] + desc.m_nFirstVertex);
                mesh.UnlockMesh(4, 6, desc);
                mesh.Draw();
            };
            for (const bool refreshed : {false, true}) {
                std::array<Pixel, kStrips> layouts = {};
                for (int frame = 0; frame < 20; ++frame) {
                    system->BeginFrame(0.015f);
                    g64ms::IMatRenderContext* ctx = system->GetRenderContext();
                    ctx->BeginRender();
                    ctx->SetRenderTarget(target);
                    ctx->Viewport(0, 0, 256, 256);
                    ctx->ClearColor4ub(0, 0, 0, 255);
                    ctx->ClearBuffers(true, true, false);
                    for (MaterialMatrixMode_t mode : {MATERIAL_PROJECTION, MATERIAL_VIEW, MATERIAL_MODEL}) {
                        ctx->MatrixMode(mode);
                        ctx->PushMatrix();
                        ctx->LoadIdentity();
                    }
                    ctx->Bind(blending, nullptr);
                    for (int strip = 0; strip < kStrips; ++strip) {
                        ctx->Viewport(strip * kStripWidth, 0, kStripWidth, 256);
                        // the third strip's mesh is fetched before the change
                        IMesh* early = strip == 2 ? ctx->GetDynamicMesh(true, nullptr, nullptr, nullptr) : nullptr;
                        blending->SetMaterialVarFlag(MATERIAL_VAR_VERTEXCOLOR, strip % 2 != 0);
                        if (refreshed) blending->RefreshPreservingMaterialVars();
                        else blending->RecomputeStateSnapshots();
                        drawBound(early ? *early : *ctx->GetDynamicMesh(true, nullptr, nullptr, nullptr));
                        if (strip == 1) ctx->ReadPixels(0, 0, 1, 1, layouts[0].data(), IMAGE_FORMAT_RGBA8888);    // the recorded bind has run and is gone
                    }
                    for (MaterialMatrixMode_t mode : {MATERIAL_PROJECTION, MATERIAL_VIEW, MATERIAL_MODEL}) {
                        ctx->MatrixMode(mode);
                        ctx->PopMatrix();
                    }
                    for (int strip = 0; strip < kStrips; ++strip)
                        ctx->ReadPixels(strip * kStripWidth + kStripWidth / 2, 128, 1, 1, layouts[static_cast<size_t>(strip)].data(), IMAGE_FORMAT_RGBA8888);
                    ctx->SetRenderTarget(nullptr);
                    ctx->EndRender();
                    system->EndFrame();
                    system->SwapBuffers();
                    Sleep(5);
                }
                system->Flush(true);
                const std::string drawn = shown(layouts[0]) + " | " + shown(layouts[1]) + " | " + shown(layouts[2]) + " | " + shown(layouts[3]);
                check(layouts[0] == layouts[2] && layouts[1] == layouts[3] && layouts[0][0] > layouts[1][0] + 10,
                      refreshed ? "and so does one refreshed while it is bound" : "a material remade while it is bound draws with its new state and layout", drawn);
            }
        }

        // The engine writes a surface's light while the frame before it may still be drawn: each draw has the light recorded before it.
        {
            g64ms::IMaterial* lit = system->CreateMaterial("g64test/kvlit", makeTree("vgui/white", "LightmappedGeneric"));
            lit->IncrementReferenceCount();
            lit->FindVar("$alpha", &found, false)->SetFloatValue(1.0f);
            lit->FindVar("$color", &found, false)->SetVecValue3(0.2f, 0.2f, 0.2f);
            int size[2] = {32, 32}, offset[2] = {};
            system->Flush(true);
            system->BeginLightmapAllocation();
            system->AllocateLightmap(size[0], size[1], offset, lit);
            system->EndLightmapAllocation();
            constexpr int page = 0;     // the only one; the quads read across all of it
            system->GetLightmapPageSize(page, &size[0], &size[1]);
            offset[0] = offset[1] = 0;
            const auto writeLight = [&](float level, bool batch) {
                std::vector<float> image(static_cast<size_t>(size[0]) * size[1] * 4, level);
                if (batch) system->BeginUpdateLightmaps();
                system->UpdateLightmap(page, size, offset, image.data(), nullptr, nullptr, nullptr);
                if (batch) system->EndUpdateLightmaps();
            };
            writeLight(0.0f, true);     // a new page's first write is made at once
            std::array<Pixel, kStrips> lights = {};
            for (int frame = 0; frame < 20; ++frame) {
                system->BeginFrame(0.015f);
                g64ms::IMatRenderContext* ctx = system->GetRenderContext();
                ctx->BeginRender();
                ctx->SetRenderTarget(target);
                for (int strip = 0; strip < kStrips; ++strip) {
                    writeLight(strip % 2 ? 0.5f : 0.05f, strip < 2);    // the second pair outside a batch
                    ctx->BindLightmapPage(page);
                    ctx->Viewport(strip * kStripWidth, 0, kStripWidth, 256);
                    ctx->DrawScreenSpaceQuad(lit);
                }
                for (int strip = 0; strip < kStrips; ++strip)
                    ctx->ReadPixels(strip * kStripWidth + kStripWidth / 2, 128, 1, 1, lights[static_cast<size_t>(strip)].data(), IMAGE_FORMAT_RGBA8888);
                ctx->SetRenderTarget(nullptr);
                ctx->EndRender();
                system->EndFrame();
                system->SwapBuffers();
                Sleep(5);
            }
            system->Flush(true);
            const std::string light = shown(lights[0]) + " | " + shown(lights[1]) + " | " + shown(lights[2]) + " | " + shown(lights[3]);
            check(lights[1][0] > lights[0][0] + 10 && lights[0] == lights[2] && lights[1] == lights[3], "light written between two draws shows from the second on", light);
            lit->DecrementReferenceCount();
        }

        check(system->FindProceduralMaterial("g64test/nothing", "Other textures", nullptr) != nullptr, "a null tree gives the error material, not a crash");
    }

    std::printf("cubemaps\n");
    {
        // As stock's LoadCubeMap: the .hdr file with HDR on, and the engine's default cubemap in place of a missing one.
        auto* hardware = static_cast<IMaterialSystemHardwareConfig*>(system->GetHardwareConfig(MATERIALSYSTEM_HARDWARECONFIG_INTERFACE_VERSION, nullptr));
        const auto envmapOf = [&](const char* name) -> std::string {
            g64ms::IMaterial* shiny = system->FindMaterial(name, "Model textures", true, nullptr);
            if (!shiny || shiny->IsErrorMaterial()) return "no material";
            shiny->IncrementReferenceCount();
            system->CacheUsedMaterials();
            bool found = false;
            g64ms::IMaterialVar* var = shiny->FindVar("$envmap", &found, false);
            auto* cubemap = found ? reinterpret_cast<g64tex::gmod::ITexture*>(var->GetTextureValue()) : nullptr;
            const std::string file = cubemap ? std::string(cubemap->GetName()) + (cubemap->IsError() ? " (error)" : "") : "no texture";
            shiny->DecrementReferenceCount();
            return file;
        };
        const bool hdrBefore = hardware->GetHDREnabled();
        const auto expect = [&](const char* material, const char* file) {
            const std::string got = envmapOf(material);
            check(got == file, material, got);
        };
        hardware->SetHDREnabled(false);
        expect("g64test/envmapldr", "engine/defaultcubemap");
        expect("g64test/envmapmissingldr", "engine/defaultcubemap");
        hardware->SetHDREnabled(true);
        check(hardware->GetHDRType() == HDR_TYPE_INTEGER, "HDR is on, of the integer kind");
        expect("g64test/envmaphdr", "engine/defaultcubemap.hdr");
        expect("g64test/envmapmissinghdr", "engine/defaultcubemap.hdr");
        hardware->SetHDREnabled(hdrBefore);
    }

    std::printf("shader DLLs of every dx level\n");
    {
        // Stock loads stdshader_dbg, then stdshader_dx6 up to the hardware's level, then the game's DLLs; Eyeball is only in dx6.
        std::vector<g64ms::IShader*> shaders(static_cast<size_t>(system->ShaderCount()));
        system->GetShaders(0, static_cast<int>(shaders.size()), shaders.data());
        const auto has = [&](const char* name) {
            for (g64ms::IShader* shader : shaders)
                if (shader && _stricmp(shader->GetName(), name) == 0) return true;
            return false;
        };
        check(has("Eyeball") && has("LightmappedTwoTexture"), "stdshader_dx6's shaders are loaded", std::to_string(shaders.size()) + " shaders");
        check(has("VertexLitGeneric_DX8") && has("VertexLitGeneric_DX7"), "stdshader_dx7 and dx8's shaders are loaded");
        check(has("VertexLitGeneric") && has("DebugLuxels"), "stdshader_dx9's and stdshader_dbg's shaders are still there");
        g64ms::IMaterial* pupil = system->FindMaterial("models/humans/male/pupil_r", "Model textures", true, nullptr);
        check(pupil && !pupil->IsErrorMaterial(), "an Eyeball material loads");
        // Eyeball's GetFallbackShader (stdshader_dx6 0x5C40) names Wireframe at every level; the fallback is taken when the
        // material is precached, as stock's InitializeShader does.
        if (pupil) static_cast<g64ms::IMaterialInternal*>(pupil)->Precache();
        check(pupil && _strnicmp(pupil->GetShaderName(), "Wireframe", 9) == 0, "Eyeball falls back to Wireframe, as stock", pupil ? pupil->GetShaderName() : "");
    }

    std::printf("the shaders' console variables\n");
    {
        // Registered by the shader DLLs as in stock, for the material thread: a new value waits for UpdateConfig, with nothing drawing.
        g64sdk::ConVar* fullbright = gameConsole()->FindVar("mat_fullbright");
        check(fullbright && gameConsole()->FindVar("r_showz_power") && gameConsole()->FindVar("mat_disable_lightwarp"), "mat_fullbright, r_showz_power and mat_disable_lightwarp are in the console");
        if (fullbright) {
            fullbright->SetValue(1);
            const bool waited = fullbright->getInt() == 0 && gameConsole()->HasQueuedMaterialThreadConVarSets();
            system->UpdateConfig(false);
            check(waited && fullbright->getInt() == 1, "a new value is taken over by UpdateConfig");
            fullbright->SetValue(0);
            system->UpdateConfig(false);
            check(fullbright->getInt() == 0, "and so is the old one");
        }
        check(g_callbackComplaints == 0, "the workers' copies of the shader DLLs add no change callback of their own", std::to_string(g_callbackComplaints) + " complaints");
    }

    std::printf("a material of every shader with nothing in it\n");
    {
        // As CreateMaterial("x", "Shader", {}) makes it, and with a texture that is not one. drawtest --bare draws them on every path; here they go
        // through the DLL as the game has it. The name is printed first: a crash leaves it as the last line.
        std::vector<g64ms::IShader*> shaders(static_cast<size_t>(system->ShaderCount()));
        system->GetShaders(0, static_cast<int>(shaders.size()), shaders.data());
        int made = 0;
        for (size_t i = 0; i < shaders.size(); ++i) {
            std::printf("\r  %-60s", shaders[i]->GetName());
            for (const bool named : {false, true}) {
                auto* tree = new ::KeyValues(shaders[i]->GetName());
                if (named) tree->SetString("$basetexture", "g64test/no_such_texture");
                g64ms::IMaterial* bare = system->CreateMaterial(("g64test/bare" + std::to_string(i) + (named ? "n" : "")).c_str(), reinterpret_cast<g64ms::KeyValues*>(tree));
                if (!bare || bare->IsErrorMaterial()) continue;
                ++made;
                bare->IsTranslucent();
                bare->IsAlphaTested();
                system->BeginFrame(0.015f);
                g64ms::IMatRenderContext* ctx = system->GetRenderContext();
                ctx->BeginRender();
                for (int draw = 0; draw < 4; ++draw) ctx->DrawScreenSpaceQuad(bare);
                ctx->EndRender();
                system->EndFrame();
                system->SwapBuffers();
            }
            system->Flush(true);
        }
        std::printf("\r%-64s\r", "");
        check(made == 2 * static_cast<int>(shaders.size()), "they are made and drawn", std::to_string(made) + " materials of " + std::to_string(shaders.size()) + " shaders");
    }

    std::printf("sub-rectangle materials\n");
    {
        struct SubRectCase {
            const char* name;
            const char* page;
            float position[2];
            float size[2];
        };
        // The files are in sourceengine\hl2_misc_dir.vpk.
        const SubRectCase cases[] = {
            {"decals/concrete/shot1_subrect", "decals/decals_mod2x", {0.0f, 0.0f}, {64.0f, 64.0f}},
            {"effects/blood_drop", "particle/particle_composite", {0.0f, 64.0f}, {64.0f, 64.0f}},
        };
        const auto equalish = [](float a, float b) { return std::fabs(a - b) < 1e-5f; };
        for (const SubRectCase& test : cases) {
            std::printf("  %s\n", test.name);
            g64ms::IMaterial* rect = system->FindMaterial(test.name, "Decal textures", true, nullptr);
            check(rect && !rect->IsErrorMaterial(), "FindMaterial gives the sub-rectangle");
            if (!rect) continue;
            check(rect->InMaterialPage(), "InMaterialPage");
            g64ms::IMaterial* page = rect->GetMaterialPage();
            check(page && _stricmp(page->GetName(), test.page) == 0, "GetMaterialPage is the $Material", page ? page->GetName() : "null");
            check(std::strcmp(rect->GetName(), test.name) == 0, "the sub-rectangle keeps its own name");
            check(rect->GetMappingWidth() == static_cast<int>(test.size[0]) && rect->GetMappingHeight() == static_cast<int>(test.size[1]),
                  "the mapping size is $Size", std::to_string(rect->GetMappingWidth()) + "x" + std::to_string(rect->GetMappingHeight()));
            if (!page) continue;
            const float pageWidth = static_cast<float>(page->GetMappingWidth());
            const float pageHeight = static_cast<float>(page->GetMappingHeight());
            float offset[2] = {}, scale[2] = {};
            rect->GetMaterialOffset(offset);
            rect->GetMaterialScale(scale);
            char detail[160];
            std::snprintf(detail, sizeof detail, "page %gx%g, offset %g %g, scale %g %g", pageWidth, pageHeight, offset[0], offset[1], scale[0], scale[1]);
            check(equalish(offset[0], (test.position[0] + 1.0f) / pageWidth) && equalish(offset[1], (test.position[1] + 1.0f) / pageHeight),
                  "the offset is ($Pos + 1) over the page size", detail);
            check(equalish(scale[0], (test.size[0] - 2.0f) / pageWidth) && equalish(scale[1], (test.size[1] - 2.0f) / pageHeight),
                  "the scale is ($Size - 2) over the page size", detail);
            check(std::strcmp(rect->GetShaderName(), page->GetShaderName()) == 0, "the shader is the page's", rect->GetShaderName());
            bool found = false;
            g64ms::IMaterialVar* material = rect->FindVar("$material", &found, false);
            check(found && _stricmp(material->GetStringValue(), test.page) == 0, "the file's keys are the sub-rectangle's own vars");
        }
        // Water has a reflection target before its normal map among its parameters: the normal map sizes it.
        g64ms::IMaterial* water = system->FindMaterial("gm_construct/water_13", "World textures", true, nullptr);
        check(water->GetMappingWidth() == 256 && water->GetMappingHeight() == 256, "water is sized by its normal map",
              std::to_string(water->GetMappingWidth()) + "x" + std::to_string(water->GetMappingHeight()));
        // The engine's bounced light: the reflectivity in the header of brickfloor001a.vtf; water has no base texture.
        g64ms::IMaterial* brick = system->FindMaterial("brick/brickfloor001a", "World textures", true, nullptr);
        g64ms::MaterialVec3 bounced{}, still{};
        brick->GetReflectivity(bounced);
        water->GetReflectivity(still);
        check(equalish(bounced.x, 0.226825f) && equalish(bounced.y, 0.151386f) && equalish(bounced.z, 0.102257f), "a material reflects as its base texture",
              std::to_string(bounced.x) + " " + std::to_string(bounced.y) + " " + std::to_string(bounced.z));
        check(equalish(still.x, 0.2f) && equalish(still.y, 0.2f) && equalish(still.z, 0.2f), "a material without a base texture reflects a fifth");
        float sample[3] = {};
        brick->GetLowResColorSample(0.3f, 0.6f, sample);
        check(sample[0] > sample[2] && sample[0] < 1.0f && sample[2] > 0.0f, "the low resolution sample is the brick's",
              std::to_string(sample[0]) + " " + std::to_string(sample[1]) + " " + std::to_string(sample[2]));
        g64ms::IMaterial* shot = system->FindMaterial("decals/concrete/shot1_subrect", "Decal textures", true, nullptr);
        bool found = false;
        g64ms::IMaterialVar* decalScale = shot->FindVar("$decalscale", &found, false);
        check(found && equalish(decalScale->GetFloatValueInternal(), 0.1f), "$decalscale as the engine reads it for the decal's size");
        g64ms::IMaterialVar* modelMaterial = shot->FindVar("$modelmaterial", &found, false);
        check(found && _stricmp(modelMaterial->GetStringValue(), "decals/concrete/shot1") == 0, "$modelmaterial");
        const int pageRefs = refs(shot->GetMaterialPage());
        check(pageRefs >= 1, "the sub-rectangle holds a reference on its page", std::to_string(pageRefs));
        for (int frame = 0; frame < 5; ++frame) {
            system->BeginFrame(0.015f);
            g64ms::IMatRenderContext* ctx = system->GetRenderContext();
            ctx->BeginRender();
            ctx->SetRenderTarget(target);
            ctx->Viewport(0, 0, 64, 64);
            ctx->DrawScreenSpaceQuad(shot);
            ctx->SetRenderTarget(nullptr);
            ctx->EndRender();
            system->EndFrame();
            system->SwapBuffers();
        }
        system->Flush(true);
        check(true, "a sub-rectangle draws with its page");
        {
            // Stock's Bind keeps the material's GetRealTimeVersion, which a sub-rectangle answers with itself (0xEF70).
            g64ms::IMatRenderContext* ctx = system->GetRenderContext();
            ctx->BeginRender();
            ctx->Bind(shot, nullptr);
            check(ctx->GetCurrentMaterial() == shot, "GetCurrentMaterial after binding a sub-rectangle is the sub-rectangle, not its page");
            check(static_cast<g64ms::IMaterialSystemInternal*>(system)->GetCurrentMaterial() == shot, "and the material system's answers the same");
            ctx->EndRender();
            system->Flush(true);
        }
    }

    std::printf("batch\n");
    {
        // A static mesh with one triangle, drawn plainly and through BeginBatch / BindBatch / DrawBatch.
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->Bind(material, nullptr);
        ::IMesh* mesh = ctx->CreateStaticMesh(material->GetVertexFormat(), "Other textures", material);
        check(mesh != nullptr, "CreateStaticMesh");
        if (mesh) {
            MeshDesc_t desc;
            mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
            mesh->LockMesh(3, 3, desc);
            const float positions[3][3] = {{-0.5f, -0.5f, 0.0f}, {0.5f, -0.5f, 0.0f}, {0.0f, 0.5f, 0.0f}};
            for (int i = 0; i < 3 && desc.m_pPosition; ++i) {
                auto* position = reinterpret_cast<float*>(reinterpret_cast<unsigned char*>(desc.m_pPosition) + static_cast<size_t>(i) * desc.m_VertexSize_Position);
                std::memcpy(position, positions[i], sizeof positions[i]);
                desc.m_pIndices[i] = static_cast<unsigned short>(i);
            }
            mesh->UnlockMesh(3, 3, desc);
            mesh->Draw(0, 3);
            ctx->DrawBatch(0, 3);   // before BindBatch: a warning, no draw, no crash
            ctx->BeginBatch(mesh);
            ctx->BindBatch(mesh, material);
            ctx->DrawBatch(0, 3);
            ctx->DrawBatch(0, 3);
            ctx->EndBatch();
            ctx->DrawBatch(0, 3);   // after EndBatch: the batch is gone
            ctx->DestroyStaticMesh(mesh);
        }
        ctx->EndRender();
        system->Flush(true);
        check(true, "the batch path runs");
    }

    std::printf("config\n");
    {
        system->UpdateConfig(false);
        // The engine asks every frame (engine.dll 1147A0) and redownloads all lightmaps on true: an unchanged configuration says false.
        check(!system->UpdateConfig(false), "UpdateConfig with nothing changed asks for no lightmap redownload");
        check(!system->UpdateConfig(true), "nor when forced with nothing changed (stock 0x1f090 compares first)");
        MaterialSystem_Config_t before = system->GetCurrentConfigForVideoCard();
        MaterialSystem_Config_t changed = before;
        changed.skipMipLevels = before.skipMipLevels + 1;
        check(!system->OverrideConfig(changed, false) && system->GetCurrentConfigForVideoCard().skipMipLevels == before.skipMipLevels + 1, "OverrideConfig applies a picmip change without a lightmap redownload");
        check(system->OverrideConfig(before, true) && system->GetCurrentConfigForVideoCard().skipMipLevels == before.skipMipLevels, "and a forced change takes it back and asks for one");
        changed = before;
        changed.bAllowCheats = !before.bAllowCheats;
        check(system->OverrideConfig(changed, false), "a change of bAllowCheats asks for a lightmap redownload");
        system->OverrideConfig(before, false);
        check(system->SupportsMSAAMode(0) || !system->SupportsMSAAMode(0), "SupportsMSAAMode answers");
        check(!system->SupportsCSAAMode(8, 2), "SupportsCSAAMode is the shader API's answer: none");
        {
            DEVMODEW desktop{};
            desktop.dmSize = sizeof desktop;
            EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &desktop);
            MaterialVideoMode_t displayMode{};
            system->GetDisplayMode(displayMode);
            check(displayMode.m_Width == int(desktop.dmPelsWidth) && displayMode.m_Height == int(desktop.dmPelsHeight),
                  "GetDisplayMode is the desktop's mode, not the game's size (the engine clamps the saved size to it at start)");
        }
        check(static_cast<g64ms::IMaterialSystemInternal*>(system)->GetCurrentMaterial() == system->GetRenderContext()->GetCurrentMaterial(), "GetCurrentMaterial matches the render context's");
        {
            g64ms::IMaterial* first = system->FindMaterial("g64test/unlit2", "Other textures", true, nullptr);
            g64ms::IMaterial* second = system->FindMaterial("g64test/flat", "Other textures", true, nullptr);
            system->BeginLightmapAllocation();
            // Stock numbers every material 0, 1, 2 ... in dictionary order: each number once, all below the material count.
            const int count = system->GetNumMaterials();
            std::vector<bool> seen(static_cast<size_t>((std::max)(count, 0)), false);
            bool distinct = count >= 2;
            for (auto handle = system->FirstMaterial(); handle != system->InvalidMaterial(); handle = system->NextMaterial(handle)) {
                const int id = system->GetMaterial(handle)->GetEnumerationID();
                if (id < 0 || id >= count || seen[static_cast<size_t>(id)]) distinct = false;
                else seen[static_cast<size_t>(id)] = true;
            }
            check(distinct && first->GetEnumerationID() != second->GetEnumerationID(),
                  "BeginLightmapAllocation numbers every material once, below the material count (the engine sorts the world's surfaces by the number)");
            system->EndLightmapAllocation();
        }
        check(createInterface("ShaderDLL004", nullptr) != nullptr, "ShaderDLL004 is served");
    }

    // Each setting of the video options pages as the engine applies it: OverrideConfig on the game thread, then the frames after it (a new
    // video mode is applied in SwapBuffers, rebuilt materials and textures finish in the background). Neither the call nor any of the
    // frames after it may hold the game thread longer than kChangeBudgetMs beyond what a frame costs anyway.
    std::printf("settings changed in game\n");
    {
        std::vector<g64ms::IMaterial*> walls;
        for (const std::string& name : gameWallMaterials()) {
            g64ms::IMaterial* wall = system->FindMaterial(name.c_str(), "World textures", true, nullptr);
            if (!wall || wall->IsErrorMaterial()) continue;
            wall->IncrementReferenceCount();
            walls.push_back(wall);
        }
        double started = nowMs();
        system->CacheUsedMaterials();
        check(walls.size() >= 200, "the material set: wall materials of the game's packs",
              std::to_string(walls.size()) + " materials, made in " + std::to_string(static_cast<int>(nowMs() - started)) + " ms");

        const auto drawFrame = [&] {
            const double frameStart = nowMs();
            system->BeginFrame(0.015f);
            g64ms::IMatRenderContext* ctx = system->GetRenderContext();
            ctx->BeginRender();
            ctx->SetRenderTarget(target);
            ctx->Viewport(0, 0, 256, 256);
            ctx->ClearColor4ub(10, 20, 30, 255);
            ctx->ClearBuffers(true, true, false);
            ctx->DrawScreenSpaceQuad(material);
            ctx->SetRenderTarget(nullptr);
            ctx->EndRender();
            system->EndFrame();
            system->SwapBuffers();
            return nowMs() - frameStart;
        };
        // The textures stream in; the frame cost is measured once they are resident.
        for (started = nowMs(); nowMs() - started < 3000.0;) drawFrame();
        std::vector<double> frames;
        for (int frame = 0; frame < 30; ++frame) frames.push_back(drawFrame());
        std::sort(frames.begin(), frames.end());
        const double frameMs = frames[frames.size() / 2];

        g64ms::IMaterial* sample = nullptr;
        for (g64ms::IMaterial* wall : walls)
            if (baseTextureWidth(wall) >= 256) {
                sample = wall;
                break;
            }
        const int sampleWidth = sample ? baseTextureWidth(sample) : 0;
        // Frames are drawn until the sample's texture is `width` texels wide (the textures read again for a new texture detail are
        // in place), for five seconds at most.
        struct RestreamWait {
            int width;
            double elapsedMs;
            double worstFrameMs;
        };
        const auto waitForWidth = [&](int width) {
            RestreamWait wait{baseTextureWidth(sample), 0.0, 0.0};
            const double waitStart = nowMs();
            while (wait.width != width && nowMs() - waitStart < 5000.0) {
                wait.worstFrameMs = (std::max)(wait.worstFrameMs, drawFrame());
                wait.width = baseTextureWidth(sample);
            }
            wait.elapsedMs = nowMs() - waitStart;
            return wait;
        };

        constexpr int kFramesAfterChange = 5;
        const auto timeChange = [&](const MaterialSystem_Config_t& next, double& callMs, double& worstFrameMs) {
            const double callStart = nowMs();
            system->OverrideConfig(next, false);
            callMs = nowMs() - callStart;
            worstFrameMs = 0.0;
            for (int frame = 0; frame < kFramesAfterChange; ++frame) worstFrameMs = (std::max)(worstFrameMs, drawFrame());
            // A new shader configuration shows once every material has been rebuilt for it, a few milliseconds a frame.
            const auto inPlace = [&] { return std::memcmp(&system->GetCurrentConfigForVideoCard(), &next, sizeof next) == 0; };
            while (!inPlace() && nowMs() - callStart < 10000.0) worstFrameMs = (std::max)(worstFrameMs, drawFrame());
            if (!inPlace()) check(false, "the changed configuration goes in");
        };
        std::printf("  %-40s %10s %12s %10s %12s   (a frame costs %.1f ms)\n", "setting", "call ms", "frame ms", "back ms", "frame ms", frameMs);
        for (const SettingChange& setting : kSettingChanges) {
            const MaterialSystem_Config_t before = system->GetCurrentConfigForVideoCard();
            MaterialSystem_Config_t changed = before;
            setting.change(changed);
            double callMs, frameAfterMs, backMs, frameBackMs;
            timeChange(changed, callMs, frameAfterMs);
            if (sample && changed.skipMipLevels != before.skipMipLevels) {
                // The resident textures follow the new texture detail in the background.
                const RestreamWait wait = waitForWidth(sampleWidth >> 2);
                check(wait.width == sampleWidth >> 2, "the loaded textures are streamed again at the new texture detail",
                      std::to_string(sampleWidth) + " to " + std::to_string(wait.width) + " texels wide in " + std::to_string(static_cast<int>(wait.elapsedMs)) +
                          " ms, the worst frame meanwhile " + std::to_string(static_cast<int>(wait.worstFrameMs)) + " ms");
                check(wait.worstFrameMs - frameMs <= kChangeBudgetMs, "and the frame that puts them in place stays within the budget");
            }
            timeChange(before, backMs, frameBackMs);
            std::printf("  %-40s %10.1f %12.1f %10.1f %12.1f\n", setting.what, callMs, frameAfterMs, backMs, frameBackMs);
            const double worst = (std::max)((std::max)(callMs, backMs), (std::max)(frameAfterMs, frameBackMs) - frameMs);
            if (!setting.atOnce) check(worst <= kChangeBudgetMs, setting.what, "holds the game thread " + std::to_string(static_cast<int>(worst)) + " ms at most");
        }
        if (sample) {
            const RestreamWait wait = waitForWidth(sampleWidth);
            check(wait.width == sampleWidth, "and back at full detail when it is taken back",
                  std::to_string(wait.width) + " texels wide in " + std::to_string(static_cast<int>(wait.elapsedMs)) + " ms, the worst frame meanwhile " +
                      std::to_string(static_cast<int>(wait.worstFrameMs)) + " ms");
            check(wait.worstFrameMs - frameMs <= kChangeBudgetMs, "and the frame that puts them back stays within the budget");
        }

        // Shader detail once more, looked at from inside: the rebuild over frames against the one that does every material at once.
        const auto shaderStates = [&] {
            std::vector<std::string> states;
            for (g64ms::IMaterial* wall : walls) states.push_back(stateOf(wall));
            return states;
        };
        const auto isCurrent = [&](const MaterialSystem_Config_t& wanted) {
            return std::memcmp(&system->GetCurrentConfigForVideoCard(), &wanted, sizeof wanted) == 0;
        };
        const auto drawUntilCurrent = [&](const MaterialSystem_Config_t& wanted) {
            int frames = 0;
            for (; !isCurrent(wanted) && frames < 5000; ++frames) drawFrame();
            return frames;
        };
        const MaterialSystem_Config_t stock = system->GetCurrentConfigForVideoCard();
        MaterialSystem_Config_t reduced = stock;
        reduced.SetFlag(MATSYS_VIDCFG_FLAGS_DISABLE_BUMPMAP, true);
        const std::vector<std::string> before = shaderStates();
        system->OverrideConfig(reduced, false);
        const bool underWay = !isCurrent(reduced);
        check(underWay && shaderStates() == before && isCurrent(stock), "while the rebuild is under way every material and the shaders keep the old state");
        check(!system->OverrideConfig(reduced, false) && !isCurrent(reduced), "the same request again changes nothing");

        // Made meanwhile, with a value its tree does not have (as a script sets one on the material it has just made).
        auto* tree = new ::KeyValues("UnlitGeneric");
        tree->SetString("$alpha", "1");
        g64ms::IMaterial* made = system->CreateMaterial("g64test/madewhilerebuilding", reinterpret_cast<g64ms::KeyValues*>(tree));
        made->GetVertexFormat();   // its shader state is made now, under the old configuration
        made->FindVar("$alpha", nullptr, false)->SetFloatValue(0.25f);
        // Set on materials from files: one whose replacement is built already, one whose is not, and one between two frames.
        g64ms::IMaterial* const setMeanwhile[] = {walls.front(), walls[walls.size() / 2], walls.back()};
        float alphaBefore[3];
        for (int i = 0; i < 3; ++i) alphaBefore[i] = setMeanwhile[i]->FindVar("$alpha", nullptr, false)->GetFloatValueInternal();
        setMeanwhile[0]->FindVar("$alpha", nullptr, false)->SetFloatValue(0.5f);
        setMeanwhile[2]->FindVar("$alpha", nullptr, false)->SetFloatValue(0.5f);
        drawFrame();
        const bool stillBuilding = !isCurrent(reduced);
        setMeanwhile[1]->FindVar("$alpha", nullptr, false)->SetFloatValue(0.5f);
        const int rebuildFrames = drawUntilCurrent(reduced);
        bool kept = true;
        for (int i = 0; i < 3; ++i) {
            g64ms::IMaterialVar* alpha = setMeanwhile[i]->FindVar("$alpha", nullptr, false);
            kept = kept && alpha->GetFloatValueInternal() == 0.5f;
            alpha->SetFloatValue(alphaBefore[i]);
        }
        check(stillBuilding && kept, "values set on materials while the rebuild is under way are there after it");
        check(made->FindVar("$alpha", nullptr, false)->GetFloatValueInternal() == 0.25f, "a material made while the rebuild is under way keeps what was set on it");
        made->DecrementReferenceCount();
        const std::vector<std::string> spread = shaderStates();
        bool owned = true;
        for (g64ms::IMaterial* wall : walls) owned = owned && wall->FindVar("$basetexture", nullptr, false)->GetOwningMaterial() == wall;
        check(owned, "a rebuilt material's variables name it as their owner");
        system->UncacheAllMaterials();
        system->CacheUsedMaterials();
        check(isCurrent(reduced) && spread == shaderStates(), "the rebuild over frames ends in the state the rebuild at once makes",
              std::to_string(walls.size()) + " materials, " + std::to_string(rebuildFrames) + " frames");
        check(spread != before, "and the state is another one than before");

        system->OverrideConfig(stock, false);
        drawFrame();
        system->OverrideConfig(reduced, false);
        check(isCurrent(reduced) && shaderStates() == spread, "a change taken back while it is under way leaves the materials as they were");
        system->OverrideConfig(stock, false);
        system->UncacheAllMaterials();
        system->CacheUsedMaterials();
        check(isCurrent(stock) && shaderStates() == before, "a full reload in the middle of a change ends it at once");
        for (int frame = 0; frame < 60; ++frame) drawFrame();
        for (g64ms::IMaterial* wall : walls) wall->DecrementReferenceCount();
        system->Flush(true);
    }

    std::printf("stub\n");
    {
        // Stock stub: most calls do nothing and answer with constants; lookups go to the real system once it was handed over.
        check(stub->GetThreadMode() == 0 && stub->IsRenderThreadSafe(), "stub: thread mode 0 and render thread safe");
        check(stub->GetDisplayAdapterCount() == 0 && stub->GetNumMaterials() == 0, "stub: no adapters, no materials");
        check(stub->FindMaterialEx("g64test/unlit2", "Other textures", 0, false, nullptr) == nullptr, "stub: a lookup before the real system is handed over answers null");
        stub->SetRealMaterialSystem(system);
        check(stub->FindMaterialEx("g64test/unlit2", "Other textures", 0, false, nullptr) == material, "stub: FindMaterialEx forwards to the real system");
    }

    // Materials first used by other threads while frames are drawn (docs/materialsystem-rewrite.md section 16): in the threaded mode
    // their shaders are initialised by load jobs and by the asking threads while the render thread draws. Each must draw exactly its
    // colour, and the shader parameters its file leaves out must stay undefined, as stock leaves them.
    std::printf("materials initialised while frames are drawn\n");
    {
        constexpr int kAskingThreads = 4;
        constexpr int kTargetSize = 256;
        constexpr int kCellSize = 32;
        constexpr int kCellsPerRow = kTargetSize / kCellSize;
        constexpr int kMaxFrames = 1000;
        g64ms::IMaterial* busy = system->FindMaterial("g64test/unlit2", "Other textures", true, nullptr);
        std::vector<g64ms::IMaterial*> tints(kTintCount, nullptr);
        std::atomic<int> nextTint{0};
        std::atomic<int> threadsDone{0};
        std::atomic<bool> drawing{false};
        std::vector<std::thread> asking;
        for (int t = 0; t < kAskingThreads; ++t) {
            asking.emplace_back([&] {
                while (!drawing.load()) std::this_thread::yield();
                for (int tint; (tint = nextTint.fetch_add(1)) < kTintCount;) {
                    const std::string name = "g64test/tint" + std::to_string(tint);
                    tints[tint] = system->FindMaterial(name.c_str(), "Other textures", true, nullptr);
                    tints[tint]->GetVertexFormat();   // initialises it on this thread unless a load job already does
                }
                threadsDone.fetch_add(1);
            });
        }
        int busyFrames = 0;
        for (; threadsDone.load() < kAskingThreads || busyFrames < 2; ++busyFrames) {
            system->BeginFrame(0.015f);
            g64ms::IMatRenderContext* ctx = system->GetRenderContext();
            ctx->BeginRender();
            ctx->SetRenderTarget(target);
            ctx->Viewport(0, 0, kTargetSize, kTargetSize);
            for (int quad = 0; quad < 16; ++quad) ctx->DrawScreenSpaceQuad(busy);
            ctx->SetRenderTarget(nullptr);
            ctx->EndRender();
            system->EndFrame();
            system->SwapBuffers();
            drawing.store(true);
        }
        for (std::thread& thread : asking) thread.join();

        int undefinedKept = 0;
        for (g64ms::IMaterial* tint : tints) {
            bool found = false;
            bool clean = tint && !tint->IsErrorMaterial() && tint->FindVar("$color", &found)->IsDefined();
            for (const char* unset : {"$envmap", "$envmapmask", "$detail", "$albedo"})
                clean = clean && !tint->FindVar(unset, &found)->IsDefined() && found;
            undefinedKept += clean;
        }
        check(undefinedKept == kTintCount, "the parameters a material file leaves out stay undefined",
              std::to_string(undefinedKept) + " of " + std::to_string(kTintCount) + " materials");

        // The white texture may still be streaming in: frames are drawn until every cell is exact or the frames run out.
        std::vector<unsigned char> pixels(static_cast<size_t>(kTargetSize) * kTargetSize * 4);
        int wrongCells = kTintCount;
        int frames = 0;
        for (; frames < kMaxFrames && wrongCells > 0; ++frames) {
            system->BeginFrame(0.015f);
            g64ms::IMatRenderContext* ctx = system->GetRenderContext();
            ctx->BeginRender();
            ctx->SetRenderTarget(target);
            ctx->Viewport(0, 0, kTargetSize, kTargetSize);
            ctx->ClearColor4ub(10, 20, 30, 255);
            ctx->ClearBuffers(true, true, false);
            for (int tint = 0; tint < kTintCount; ++tint) {
                const int x = tint % kCellsPerRow * kCellSize, y = tint / kCellsPerRow * kCellSize;
                ctx->DrawScreenSpaceRectangle(tints[tint], x, y, kCellSize, kCellSize, 0.0f, 0.0f, kCellSize - 1.0f, kCellSize - 1.0f, kCellSize, kCellSize);
            }
            ctx->ReadPixels(0, 0, kTargetSize, kTargetSize, pixels.data(), IMAGE_FORMAT_RGBA8888);
            ctx->SetRenderTarget(nullptr);
            ctx->EndRender();
            system->EndFrame();
            system->SwapBuffers();
            wrongCells = 0;
            for (int tint = 0; tint < kTintCount; ++tint) {
                const int centre = (tint / kCellsPerRow * kCellSize + kCellSize / 2) * kTargetSize + tint % kCellsPerRow * kCellSize + kCellSize / 2;
                const unsigned char* got = &pixels[static_cast<size_t>(centre) * 4];
                for (int channel = 0; channel < 3; ++channel)
                    if (got[channel] != (tintChannel(tint, channel) ? 255 : 0)) {
                        ++wrongCells;
                        break;
                    }
            }
            if (wrongCells > 0) Sleep(5);
        }
        check(wrongCells == 0, "every material initialised while frames were drawn draws exactly its colour",
              std::to_string(wrongCells) + " of " + std::to_string(kTintCount) + " wrong after " + std::to_string(frames) + " frames, " +
                  std::to_string(busyFrames) + " frames drawn during the initialisation");
    }
    system->Flush(true);

    // Last, because a frame drawn after ReadPixels outside a frame hangs (the same open item).
    std::printf("pixels read back\n");
    g64ms::IMaterial* flat = system->FindMaterial("g64test/flat", "Other textures", true, nullptr);
    check(flat && !flat->IsErrorMaterial(), "the flat red material is found");
    const auto readPixel = [&](g64ms::IMatRenderContext* ctx, int x, int y) {
        Pixel pixel{};
        ctx->ReadPixels(x, y, 1, 1, pixel.data(), IMAGE_FORMAT_RGBA8888);
        return pixel;
    };
    // The white texture streams in; until it is resident the quad draws with the grey stand-in.
    int framesUntilResident = 0;
    for (; framesUntilResident < 1000; ++framesUntilResident) {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        ctx->Viewport(0, 0, 256, 256);
        ctx->ClearBuffers(true, true, false);
        ctx->DrawScreenSpaceQuad(flat);
        const Pixel pixel = readPixel(ctx, 128, 128);
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
        if (pixel[0] == 255 && pixel[1] == 0) break;
        Sleep(5);
    }
    check(framesUntilResident < 1000, "the flat material's texture became resident", std::to_string(framesUntilResident) + " frames");
    // Inside a frame, between the commands: the clear colour, then the quad over it, then (frame ended) the same again.
    {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        ctx->Viewport(0, 0, 256, 256);
        ctx->ClearColor4ub(10, 20, 30, 255);
        ctx->ClearBuffers(true, true, false);
        checkPixel(readPixel(ctx, 128, 128), {10, 20, 30, 255}, "ReadPixels right after the clear returns the clear colour");
        ctx->DrawScreenSpaceQuad(flat);
        checkQuad(readPixel(ctx, 128, 128), "ReadPixels between the draw and EndFrame returns the quad colour");
        checkQuad(readPixel(ctx, 0, 255), "the quad covers the corner of the target");
        ctx->ClearBuffers(true, true, false);
        checkPixel(readPixel(ctx, 5, 5), {10, 20, 30, 255}, "a second clear after reads");
        ctx->DrawScreenSpaceQuad(flat);
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
    }
    system->Flush(true);
    {
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        checkQuad(readPixel(ctx, 128, 128), "ReadPixels after EndFrame and SwapBuffers returns the last drawn colour");
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
    }
    // The back buffer: cleared to a colour inside a frame, read before the present.
    {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->Viewport(0, 0, 640, 480);
        ctx->ClearColor4ub(40, 50, 60, 255);
        ctx->ClearBuffers(true, true, false);
        checkPixel(readPixel(ctx, 320, 240), {40, 50, 60, 255}, "the back buffer reads as the clear colour");
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
    }
    system->Flush(true);

    std::printf("colour correction\n");
    auto* correction = static_cast<g64ms::IColorCorrectionSystem*>(createInterface("COLORCORRECTION_VERSION_1", nullptr));
    check(correction != nullptr, "COLORCORRECTION_VERSION_1 is served");
    check(createInterface("DebugTextureInfo001", nullptr) != nullptr, "DebugTextureInfo001 is served (the engine stops without it)");
    check(createInterface("VBAllocTracker001", nullptr) != nullptr, "VBAllocTracker001 is served");
    if (correction) {
        // The system's tables, weights and report through the served interface (the facade over the shader API host).
        constexpr g64ms::RGBX5551 kSource{31, 0, 0, 0};
        constexpr g64ms::Color24 kMapped{10, 200, 60};
        const g64ms::ColorCorrectionHandle lookup = correction->AddLookup("g64test");
        correction->LockLookup(lookup);
        correction->SetLookup(lookup, kSource, kMapped);
        correction->UnlockLookup(lookup);
        const g64ms::Color24 entry = correction->GetLookup(lookup, kSource);
        check(entry.r == kMapped.r && entry.g == kMapped.g && entry.b == kMapped.b, "a table entry reads back");
        correction->ResetLookupWeights();   // a weight can only be raised until the next reset
        correction->SetLookupWeight(lookup, 0.25f);
        g64ms::ShaderColorCorrectionInfo info{};
        correction->GetCurrentColorCorrection(&info);
        char report[96];
        std::snprintf(report, sizeof report, "enabled %d count %d weights %g %g default %g", info.enabled, info.lookupCount, info.lookupWeights[0], info.lookupWeights[1], info.defaultWeight);
        check(info.enabled && info.lookupCount == 1 && info.lookupWeights[0] == 0.25f && info.defaultWeight == 0.75f, "the report carries the weights", report);
        correction->EnableColorCorrection(false);
        correction->GetCurrentColorCorrection(&info);
        check(!info.enabled, "colour correction can be switched off");
        correction->EnableColorCorrection(true);

        // The stock pass over the frame copy draws and the lookup volume is in its slot; an all-zero weight set adds nothing.
        g64ms::ITexture* frame = system->CreateNamedRenderTargetTextureEx("_rt_FullFrameFB", 256, 256, RT_SIZE_NO_CHANGE, IMAGE_FORMAT_RGBA8888);
        check(frame != nullptr, "the full frame target is created");
        g64ms::ITexture* other = system->CreateNamedRenderTargetTextureEx("_rt_PowerOfTwoFB", 256, 256, RT_SIZE_NO_CHANGE, IMAGE_FORMAT_RGBA8888);
        check(other != nullptr, "the power of two target is created");
        g64ms::IMaterial* pass = system->FindMaterial("g64test/cc", "Other textures", true, nullptr);
        check(pass && !pass->IsErrorMaterial(), "the colour-correction material is found");
        if (pass) {
            const auto setVar = [&](const char* name, float value) {
                bool found = false;
                g64ms::IMaterialVar* var = pass->FindVar(name, &found, false);
                if (found && var) var->SetFloatValue(value);
                else ++g_failures;
            };
            const auto drawPass = [&](float defaultWeight, float lookupWeight, g64ms::ITexture* copy) {
                setVar("$weight_default", defaultWeight);
                setVar("$weight0", lookupWeight);
                system->BeginFrame(0.015f);
                g64ms::IMatRenderContext* ctx = system->GetRenderContext();
                ctx->BeginRender();
                ctx->SetRenderTarget(frame);
                ctx->Viewport(0, 0, 256, 256);
                ctx->ClearBuffers(true, true, false);
                ctx->DrawScreenSpaceQuad(flat);
                ctx->SetRenderTarget(other);
                ctx->ClearColor4ub(0, 0, 0, 255);
                ctx->ClearBuffers(true, true, false);
                ctx->SetRenderTarget(nullptr);
                ctx->Viewport(0, 0, 640, 480);
                ctx->ClearBuffers(true, true, false);
                ctx->SetFrameBufferCopyTexture(copy, 0);
                ctx->DrawScreenSpaceQuad(pass);
                const Pixel pixel = readPixel(ctx, 320, 240);
                ctx->EndRender();
                system->EndFrame();
                system->SwapBuffers();
                return pixel;
            };
            const Pixel none = drawPass(0.0f, 0.0f, frame);
            checkPixel({none[0], none[1], none[2], 0}, {0, 0, 0, 0}, "the pass with every weight at 0 draws nothing");
            const Pixel base = drawPass(1.0f, 0.0f, frame);
            const Pixel lookupOnly = drawPass(0.0f, 1.0f, frame);
            const Pixel both = drawPass(1.0f, 1.0f, frame);
            const Pixel fromOther = drawPass(1.0f, 0.0f, other);
            checkPixel({fromOther[0], fromOther[1], fromOther[2], 0}, {0, 0, 0, 0}, "the pass reads the copy the game named, whatever its name");
            bool additive = true;
            for (size_t channel = 0; channel < 3; ++channel) additive = additive && std::abs(both[channel] - (std::min)(255, base[channel] + lookupOnly[channel])) <= 2;   // the target saturates
            check(base[0] != 0 || base[1] != 0 || base[2] != 0, "the picture's weight puts colour on the target");
            check(additive, "the weights of the pass add up");
        }
        correction->RemoveLookup(lookup);
        system->Flush(true);
    }


    std::printf("hardware morphs\n");
    {
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        testMorphs(system, ctx);

        BoxDeformation_t box;
        ctx->PushDeformation(&box);
        check(ctx->GetNumActiveDeformations() == 1, "PushDeformation counts");
        ctx->PopDeformation();
        check(ctx->GetNumActiveDeformations() == 0, "PopDeformation takes it back");
        system->Flush(true);
    }

    std::printf("slots\n");
    check(system->GetNumSortIDs() >= 0 && system->ShaderFlagCount() == 30, "ShaderFlagCount is 30");
    check(std::strcmp(system->ShaderFlagName(4), "$vertexcolor") == 0, "ShaderFlagName(4)");
    system->Shutdown();
    std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
