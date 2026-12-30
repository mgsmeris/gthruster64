// The renderer's studiorender services against the stock-interface path (docs/studiorender-rewrite.md 4.1): the same draws are
// recorded into ordered slots of G64StudioServices (executed by the render thread) and carried out at once on the material system's
// render context by the stream the stock-interface path of studiorender.dll uses, into one render target each. The two images must be
// equal, byte for byte, and must show what the draws describe.
// Usage: studiotest <mode> [bin dir]   mode 1 queued inline, 2 queued threaded (mode 0 has no render queue: the services are not served).
#include <windows.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "KeyValues.h"
#include "materialsystem/imesh.h"
#include "materialsystem/materialsystem_config.h"

#include "game_files.h"
#include "gmod/imaterialsystem.h"
#include "test_files.h"

#include "../sr/a2_connect.h"
#include "../sr/flex.h"
#include "../sr/stock_parts.h"
#include "../sr/vertex_format.h"

namespace {

int g_failures = 0;
void check(bool ok, const char* what, const std::string& detail = {}) {
    std::printf("  %s: %s%s%s\n", ok ? "ok  " : "FAIL", what, detail.empty() ? "" : " - ", detail.c_str());
    if (!ok) ++g_failures;
}

constexpr int kTargetSize = 256;
constexpr int kGlintSize = sr::kGlintTextureSize;
constexpr unsigned char kClear[4] = {10, 20, 30, 255};
constexpr float kQuadHalfWidth = 0.3f;
constexpr float kQuadHalfHeight = 0.5f;
constexpr float kQuadCenters[2] = {-0.5f, 0.5f};
constexpr int kVerticesPerQuad = 4;
constexpr int kIndicesPerQuad = 6;
// Counter-clockwise on screen: a render target is drawn upside down, so the corners of the quad run the other way round.
constexpr uint16_t kQuadIndices[kIndicesPerQuad] = {0, 2, 1, 0, 3, 2};

using Image = std::vector<unsigned char>;
using Pixel = std::array<unsigned char, 4>;

Pixel pixelAt(const Image& image, int size, int x, int y) {
    const unsigned char* at = image.data() + (static_cast<size_t>(y) * size + x) * 4;
    return {at[0], at[1], at[2], at[3]};
}

std::string describe(const Pixel& p) {
    char text[40];
    std::snprintf(text, sizeof text, "%d,%d,%d", p[0], p[1], p[2]);
    return text;
}

// The flex of the test geometry: one target on the vertices of the second quad, a shift to the left. Its weights come from two controllers.
constexpr uint32_t kFlexedGroup = 0;
constexpr uint16_t kFlexTarget = 5000;   // past the 2048 flexes the weight texture holds: a model with many flexed meshes numbers them this high
constexpr float kFlexShift = -0.5f;
constexpr uint8_t kFlexSpeed = 128, kFlexSide = 64;
const float kControllerWeights[2] = {0.8f, 0.5f};
const float kControllerDelayed[2] = {0.3f, 0.1f};

sr::FlexRecord flexRecord() {
    sr::FlexRecord record;
    record.flexDesc = 0;
    record.target[0] = 0.0f; record.target[1] = 1.0f;   // the controller weight as it is
    record.flexPair = 1;
    return record;
}

std::vector<sr::FlexDelta> flexDeltas() {
    std::vector<sr::FlexDelta> deltas;
    for (uint32_t v = 0; v < static_cast<uint32_t>(kVerticesPerQuad); ++v) {
        sr::FlexDelta delta{};
        delta.vertex = v;
        delta.record = kFlexTarget;
        delta.speed = kFlexSpeed;
        delta.side = kFlexSide;
        delta.position.x = kFlexShift;
        deltas.push_back(delta);
    }
    return deltas;
}

// Two quads in one geometry: the vertices of the second are reached through a base vertex, the way the model packer addresses the
// groups of a shared buffer. Positions are clip space, so the matrices stay the identity.
struct TestGeometry {
    std::vector<float> positions;    // three floats per vertex
    std::vector<uint16_t> indices;   // relative to the base vertex of their range
    sr::VertexLayout layout;
    sr::GeometryDesc desc;
    std::vector<uint8_t> blob;
};

// `secondBase` is the base vertex of the second quad: the vertices between the quads, if there are any, belong to no triangle. `flexed`
// gives the second quad its flex.
TestGeometry makeGeometry(g64ms::IMaterial* material, uint32_t secondBase = kVerticesPerQuad, bool flexed = true) {
    TestGeometry g;
    g.positions.assign((static_cast<size_t>(secondBase) + kVerticesPerQuad) * 3, 0.0f);
    const uint32_t bases[2] = {0, secondBase};
    for (int quad = 0; quad < 2; ++quad) {
        const float corners[kVerticesPerQuad][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (int corner = 0; corner < kVerticesPerQuad; ++corner) {
            float* position = &g.positions[(static_cast<size_t>(bases[quad]) + static_cast<size_t>(corner)) * 3];
            position[0] = kQuadCenters[quad] + corners[corner][0] * kQuadHalfWidth;
            position[1] = corners[corner][1] * kQuadHalfHeight;
        }
        g.indices.insert(g.indices.end(), std::begin(kQuadIndices), std::end(kQuadIndices));
    }
    std::string error;
    const bool made = sr::makeVertexLayout(sr::completeFormat(material->GetVertexFormat(), false), &g.layout, &error);
    if (!made) std::printf("  makeVertexLayout: %s\n", error.c_str());
    g.desc.layout = g.layout;
    g.desc.vertexCount = static_cast<uint32_t>(g.positions.size() / 3);
    g.desc.indexCount = static_cast<uint32_t>(g.indices.size());
    g.desc.indexOffset = static_cast<size_t>(g.desc.vertexCount) * g.layout.stride;
    if (flexed) {
        sr::RangeMorph morph;
        morph.group = kFlexedGroup;
        morph.baseVertex = secondBase;
        morph.firstTarget = kFlexTarget;
        morph.endTarget = kFlexTarget + 1;
        morph.fixedScale = 32000.0f / std::fabs(kFlexShift);
        for (const sr::FlexDelta& delta : flexDeltas()) {
            morph.vertices.push_back({delta.vertex, delta.record, delta.speed, delta.side, {delta.position.x, delta.position.y, delta.position.z}, {}, 0.0f});
        }
        g.desc.morphs.push_back(std::move(morph));
    }
    g.blob.assign(g.desc.indexOffset + g.indices.size() * sizeof(uint16_t), 0);
    for (uint32_t v = 0; v < g.desc.vertexCount; ++v) {
        std::memcpy(g.blob.data() + static_cast<size_t>(v) * g.layout.stride + static_cast<size_t>(g.layout.position), &g.positions[v * 3], sizeof(float) * 3);
    }
    std::memcpy(g.blob.data() + g.desc.indexOffset, g.indices.data(), g.indices.size() * sizeof(uint16_t));
    return g;
}

constexpr sr::BoneMatrix kIdentity = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};

struct Scene {
    const char* name;
    // Records the draws of one model; `bind` is the token of the material on the path being run.
    std::function<void(sr::SubStream&, sr::BindToken bind, sr::GeometryHandle geometry)> record;
    bool glint = false;
    const char* material = "g64test/flat";
    int probeX = -1;        // a pixel of the row at mid height that the scene colours, once its material, shaders and morph are ready; -1: no wait
    bool flexed = false;    // the scene draws the second quad through the morph of its range
    bool quadAfter = false; // the game draws a quad of its own after the scene
};



void setIdentityMatrices(g64ms::IMatRenderContext& ctx) {
    for (const MaterialMatrixMode_t mode : {MATERIAL_MODEL, MATERIAL_VIEW, MATERIAL_PROJECTION}) {
        ctx.MatrixMode(mode);
        ctx.LoadIdentity();
    }
}

Image readTarget(g64ms::IMatRenderContext& ctx, int size) {
    Image pixels(static_cast<size_t>(size) * size * 4);
    ctx.ReadPixels(0, 0, size, size, pixels.data(), IMAGE_FORMAT_RGBA8888);
    return pixels;
}

}   // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) return std::printf("usage: studiotest <1|2> [bin dir]\n"), 2;
    const std::string mode = argv[1];
    const std::string bin = argc > 2 ? argv[2] : "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\bin\\win64";
    std::string root = bin.substr(0, bin.rfind('\\'));
    root = root.substr(0, root.rfind('\\'));
    root += "\\";
    std::printf("studiotest: studiorender services in mode %s\n", mode.c_str());
    SetEnvironmentVariableA("G64_MATSYS_MODE", mode.c_str());
    if (!GetEnvironmentVariableA("SA12_DEBUG", nullptr, 0)) SetEnvironmentVariableA("SA12_DEBUG", "1");
    SetEnvironmentVariableA("SA12_SYNC_SHADERS", "1");
    SetEnvironmentVariableA("G64_SHADER_DLL_DIR", bin.c_str());
    SetEnvironmentVariableA("G64_GAME_ROOT", root.substr(0, root.size() - 1).c_str());
    if (!g_files.mount(root)) return std::printf("game packs not found under %s\n", root.c_str()), 1;

    const HMODULE dll = LoadLibraryA("obj\\matsystem\\materialsystem.dll");
    if (!dll) return std::printf("materialsystem.dll does not load\n"), 1;
    const auto createInterface = reinterpret_cast<g64ms::CreateInterfaceFn>(GetProcAddress(dll, "CreateInterface"));
    auto* system = static_cast<g64ms::IMaterialSystem*>(createInterface("VMaterialSystem080", nullptr));
    // The shaders' morph combos need fast vertex textures, which the renderer reports only with gfx_gpu_flex (the game
    // turns it on with mod_studiorender).
    using SetGpuFlexFn = void (*)(bool);
    const HMODULE renderer = GetModuleHandleA("g64render.dll");
    const auto setGpuFlex = renderer ? reinterpret_cast<SetGpuFlexFn>(GetProcAddress(renderer, "Sa12SetGpuFlex")) : nullptr;
    if (!setGpuFlex) return std::printf("g64render.dll has no Sa12SetGpuFlex\n"), 1;
    setGpuFlex(true);
    if (!system || !system->Connect(&engineFactory) || static_cast<::IAppSystem*>(system)->Init() != INIT_OK) return std::printf("no material system\n"), 1;
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"studiotest";
    RegisterClassW(&wc);
    HWND window = CreateWindowExW(0, L"studiotest", L"studiotest", WS_OVERLAPPEDWINDOW, 0, 0, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
    MaterialSystem_Config_t config;
    config.m_VideoMode.m_Width = 640;
    config.m_VideoMode.m_Height = 480;
    config.SetFlag(MATSYS_VIDCFG_FLAGS_WINDOWED, true);
    if (!system->SetMode(window, config)) return std::printf("SetMode failed\n"), 1;
    system->ModInit();

    auto* services = static_cast<sr::StudioServiceSet*>(createInterface(sr::kStudioServicesName, nullptr));
    check(services && services->front && services->geometry, "G64StudioServices is served in the queued modes");
    if (!services) return 1;
    sr::RenderFront& front = *services->front;
    sr::GeometryService& geometryService = *services->geometry;
    check(front.recordsAsynchronously(), "the renderer's front records asynchronously");

    // A slot reserved but not yet filled when the game thread makes a synchronous call (the static-prop map load: a model
    // batch still open, then a call that waits for the render thread, such as ReadPixels): the queue must have the drawer fill it first, or the render thread
    // waits for the slot while the game thread waits for the render thread.
    {
        struct Pending {
            sr::RenderFront* front;
            sr::OrderedSlot slot;
            int flushes;
        } pending{&front, front.reserveOrdered(), 0};
        front.setPendingFlush([](void* context) {
            auto& p = *static_cast<Pending*>(context);
            ++p.flushes;
            if (!p.slot) return;
            p.front->closeSubStream(p.front->openSubStream(p.slot));
            p.slot = {};
        }, &pending);
        std::atomic<bool> done{false};
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        std::thread watchdog([&] {
            for (int i = 0; i < 200 && !done.load(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (!done.load()) {
                std::printf("  FAIL: a synchronous call with an unfilled studio slot hangs\n");
                std::fflush(stdout);
                ExitProcess(1);
            }
        });
        unsigned char pixel[4] = {};
        ctx->ReadPixels(0, 0, 1, 1, pixel, IMAGE_FORMAT_RGBA8888);
        done = true;
        watchdog.join();
        front.setPendingFlush(nullptr, nullptr);
        check(pending.flushes >= 1 && !pending.slot, "a synchronous call has the drawer fill its open slots before it waits");
    }

    g64ms::IMaterial* flat = system->FindMaterial("g64test/flat", "Other textures", true, nullptr);
    check(flat && !flat->IsErrorMaterial(), "the flat test material loads");
    if (!flat) return 1;
    g64ms::ITexture* target = system->CreateNamedRenderTargetTextureEx("_rt_studiotest", kTargetSize, kTargetSize, RT_SIZE_NO_CHANGE, IMAGE_FORMAT_RGBA8888);
    g64ms::ITexture* glintTarget = system->CreateNamedRenderTargetTextureEx("_rt_studiotest_glint", kGlintSize, kGlintSize, RT_SIZE_NO_CHANGE, IMAGE_FORMAT_BGRA8888);
    check(target && glintTarget, "the render targets are made");

    const TestGeometry geometry = makeGeometry(flat);
    const sr::GeometryHandle handle = geometryService.createGeometry(geometry.desc, std::vector<uint8_t>(geometry.blob));
    check(handle != sr::kNoGeometry, "createGeometry returns a handle");
    sr::StockFront stockFront(*system);
    const sr::GeometryHandle stockHandle = stockFront.createGeometry(geometry.desc, std::vector<uint8_t>(geometry.blob));
    check(stockFront.isResident(stockHandle) && !stockFront.recordsAsynchronously(), "the stock-interface front builds its geometry on the game thread and records inline");

    // One glint quad over the whole target; the glint shader decides what it leaves of the colour.
    const sr::GlintVertex glintQuad[sr::kGlintVerticesPerQuad] = {
        {{-1, -1, 0}, {0, 0}, {16, 16}, {1, 0.5f, 0.25f}},
        {{1, -1, 0}, {32, 0}, {16, 16}, {1, 0.5f, 0.25f}},
        {{1, 1, 0}, {32, 32}, {16, 16}, {1, 0.5f, 0.25f}},
        {{-1, 1, 0}, {0, 32}, {16, 16}, {1, 0.5f, 0.25f}},
    };

    // Per-vertex lighting of a static prop: a mesh of vertex colours, one per vertex of the geometry, starting at the group's first vertex.
    ::IMesh* colorMesh = nullptr;
    {
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        colorMesh = ctx->CreateStaticMesh(VERTEX_COLOR, "Other textures");
        MeshDesc_t desc;
        colorMesh->SetPrimitiveType(MATERIAL_POINTS);
        colorMesh->LockMesh(geometry.desc.vertexCount, 0, desc);
        for (uint32_t v = 0; v < geometry.desc.vertexCount && desc.m_pColor; ++v) {
            unsigned char* color = reinterpret_cast<unsigned char*>(desc.m_pColor) + static_cast<size_t>(v) * desc.m_VertexSize_Color;
            // BGRA: the first quad's vertices are green, the second's red
            const bool secondQuad = v >= static_cast<uint32_t>(kVerticesPerQuad);
            color[0] = 0; color[1] = secondQuad ? 0 : 255; color[2] = secondQuad ? 255 : 0; color[3] = 255;
        }
        colorMesh->UnlockMesh(geometry.desc.vertexCount, 0, desc);
        ctx->EndRender();
        system->Flush(true);
    }
    check(colorMesh != nullptr, "a mesh of vertex colours is made");

    const std::vector<Scene> scenes = {
        {"both ranges of a shared geometry",
         [&](sr::SubStream& stream, sr::BindToken bind, sr::GeometryHandle geometryHandle) {
             stream.setModelMatrix(kIdentity);
             stream.bind(bind);
             stream.drawGeometry(geometryHandle, 0, 0, kIndicesPerQuad);
             stream.drawGeometry(geometryHandle, kVerticesPerQuad, kIndicesPerQuad, kIndicesPerQuad);
         }},
        {"colour modulation and a range alone",
         [&](sr::SubStream& stream, sr::BindToken bind, sr::GeometryHandle geometryHandle) {
             const float cyan[4] = {0.0f, 1.0f, 1.0f, 1.0f};
             stream.setModelMatrix(kIdentity);
             stream.setColorModulation(cyan);
             stream.bind(bind);
             stream.drawGeometry(geometryHandle, kVerticesPerQuad, kIndicesPerQuad, kIndicesPerQuad);
         }},
        {"colour stream of a static prop",
         [&](sr::SubStream& stream, sr::BindToken bind, sr::GeometryHandle geometryHandle) {
             // no ambient light: what the quads show comes from the colour stream alone
             const sr::Vec4 cube[6] = {};
             sr::ColorStream colors;
             colors.mesh = colorMesh;
             colors.vertexCount = static_cast<int32_t>(geometry.desc.vertexCount);
             stream.setModelMatrix(kIdentity);
             stream.setLighting(cube, 0, nullptr);
             stream.setColorStream(&colors);
             stream.bind(bind);
             stream.drawGeometry(geometryHandle, 0, 0, kIndicesPerQuad);
             colors.vertexOffsetInBytes = kVerticesPerQuad * 4;
             stream.setColorStream(&colors);
             stream.drawGeometry(geometryHandle, kVerticesPerQuad, kIndicesPerQuad, kIndicesPerQuad);
         },
         false, "g64test/lit", kTargetSize / 4},
        {"a range moved by its flex",
         [&](sr::SubStream& stream, sr::BindToken bind, sr::GeometryHandle geometryHandle) {
             const std::vector<sr::FlexRecord> records(kFlexTarget + 1, flexRecord());
             const sr::FlexActivation activation = sr::activateFlex(records[kFlexTarget], {{kControllerWeights}, {kControllerDelayed}});
             const float values[4] = {activation.weight, activation.delayedWeight, activation.pairWeight, activation.pairDelayedWeight};
             stream.setModelMatrix(kIdentity);
             stream.bind(bind);
             stream.morphWeights(geometryHandle, kFlexedGroup, values, kFlexTarget);
             stream.drawGeometry(geometryHandle, kVerticesPerQuad, kIndicesPerQuad, kIndicesPerQuad);
         },
         false, "g64test/flat", kTargetSize / 2, true},
        {"eye glint render target",
         [&](sr::SubStream& stream, sr::BindToken bind, sr::GeometryHandle geometryHandle) {
             sr::EyeGlintDraw glint;
             glint.texture = glintTarget;
             glint.vertices = glintQuad;
             glint.quadCount = 1;
             stream.setModelMatrix(kIdentity);
             stream.bind(bind);
             stream.setGlint(glint);
             stream.drawGeometry(geometryHandle, 0, 0, kIndicesPerQuad);
         },
         true},
        {"the game's own quad after a skinned model",
         [&](sr::SubStream& stream, sr::BindToken bind, sr::GeometryHandle geometryHandle) {
             const sr::BoneMatrix outOfView = {{{1, 0, 0, 100}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
             stream.setBonePalette(&outOfView, 1);
             stream.bind(bind);
             stream.drawGeometry(geometryHandle, 0, 0, kIndicesPerQuad);
         },
         false, "g64test/flat", -1, false, true},
    };

    struct Result {
        Image color;
        Image glint;
    };
    // A quad the game draws itself, in the middle of the target when the context's matrices are the identity.
    const auto drawCentreQuad = [&](g64ms::IMatRenderContext& ctx) {
        ctx.Bind(flat, nullptr);
        ::IMesh* mesh = ctx.GetDynamicMesh(true, nullptr, nullptr, flat);
        MeshDesc_t desc;
        mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
        mesh->LockMesh(kVerticesPerQuad, kIndicesPerQuad, desc);
        const float corners[kVerticesPerQuad][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}};
        for (int v = 0; v < kVerticesPerQuad; ++v) {
            auto* position = reinterpret_cast<float*>(reinterpret_cast<unsigned char*>(desc.m_pPosition) + static_cast<size_t>(v) * desc.m_VertexSize_Position);
            position[0] = corners[v][0];
            position[1] = corners[v][1];
            position[2] = 0.0f;
        }
        for (int i = 0; i < kIndicesPerQuad; ++i) desc.m_pIndices[i] = kQuadIndices[i];
        mesh->UnlockMesh(kVerticesPerQuad, kIndicesPerQuad, desc);
        mesh->Draw();
    };
    // The draws of a scene through one front: the ordered slot, its sub-stream opened and closed on this thread or, for a front that records
    // asynchronously, on a worker that takes its time.
    const auto run = [&](const Scene& scene, sr::RenderFront& through, sr::GeometryHandle geometryHandle, bool fromWorker) {
        Result result;
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        ctx->Viewport(0, 0, kTargetSize, kTargetSize);
        ctx->ClearColor4ub(kClear[0], kClear[1], kClear[2], kClear[3]);
        ctx->ClearBuffers(true, true, false);
        setIdentityMatrices(*ctx);
        g64ms::IMaterial* sceneMaterial = system->FindMaterial(scene.material, "Other textures", true, nullptr);
        const sr::BindToken token = through.prepareBind(sceneMaterial, nullptr);
        const sr::OrderedSlot slot = through.reserveOrdered();
        const auto record = [&] {
            if (fromWorker) std::this_thread::sleep_for(std::chrono::milliseconds(30));
            sr::SubStream* stream = through.openSubStream(slot);
            scene.record(*stream, token, geometryHandle);
            through.closeSubStream(stream);
        };
        std::thread worker;
        if (fromWorker) worker = std::thread(record); else record();
        if (scene.quadAfter) drawCentreQuad(*ctx);
        result.color = readTarget(*ctx, kTargetSize);
        if (worker.joinable()) worker.join();
        if (scene.glint) {
            ctx->SetRenderTarget(glintTarget);
            ctx->Viewport(0, 0, kGlintSize, kGlintSize);
            result.glint = readTarget(*ctx, kGlintSize);
        }
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
        system->Flush(true);
        return result;
    };

    // A material loads on a job; a draw with a material still loading is skipped, so the test draws with it until it is ready.
    for (int frame = 0; frame < 40; ++frame) {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->DrawScreenSpaceQuad(flat);
        ctx->DrawScreenSpaceQuad(system->FindMaterial("___glintbuildmaterial", "Other textures", false, nullptr));
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
    }
    system->Flush(true);

    {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        ctx->Viewport(0, 0, kTargetSize, kTargetSize);
        ctx->ClearColor4ub(kClear[0], kClear[1], kClear[2], kClear[3]);
        ctx->ClearBuffers(true, true, false);
        setIdentityMatrices(*ctx);
        ctx->DrawScreenSpaceQuad(flat);
        const Image quad = readTarget(*ctx, kTargetSize);
        check(describe(pixelAt(quad, kTargetSize, kTargetSize / 2, kTargetSize / 2)) == "255,0,0", "the flat material draws red through DrawScreenSpaceQuad");
        ctx->ClearBuffers(true, true, false);
        drawCentreQuad(*ctx);
        const Image dynamic = readTarget(*ctx, kTargetSize);
        check(describe(pixelAt(dynamic, kTargetSize, kTargetSize / 2, kTargetSize / 2)) == "255,0,0", "the test quad winding is front facing on a render target");
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
        system->Flush(true);
    }

    // The services may be asked for the draw's geometry before the render thread has made it.
    for (int wait = 0; wait < 1000 && !geometryService.isResident(handle); ++wait) {
        system->BeginFrame(0.015f);
        system->EndFrame();
        system->SwapBuffers();
        system->Flush(true);
    }
    check(geometryService.isResident(handle), "the geometry becomes resident");

    // What a model draw leaves in the material shows in a draw that reads the two variables, and in none that brings its own.
    float own[3];
    flat->GetColorModulation(&own[0], &own[1], &own[2]);   // red, from the material's $color
    const auto quadOf = [&](const char* expected, const char* what) {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        ctx->Viewport(0, 0, kTargetSize, kTargetSize);
        ctx->ClearColor4ub(kClear[0], kClear[1], kClear[2], kClear[3]);
        ctx->ClearBuffers(true, true, false);
        setIdentityMatrices(*ctx);
        ctx->DrawScreenSpaceQuad(flat);
        check(describe(pixelAt(readTarget(*ctx, kTargetSize), kTargetSize, kTargetSize / 2, kTargetSize / 2)) == expected, what);
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
        system->Flush(true);
    };
    const auto leaves = [&](const float* color, float alpha) {
        float left[3];
        flat->GetColorModulation(&left[0], &left[1], &left[2]);
        return left[0] == color[0] && left[1] == color[1] && left[2] == color[2] && flat->GetAlphaModulation() == alpha;
    };
    const float blue[3] = {0, 0, 1}, green[3] = {0, 1, 0}, white[3] = {1, 1, 1};
    front.modulate(flat, blue, 0.5f);
    check(leaves(blue, 0.5f), "a model draw leaves its colour in $color and $alpha");
    front.modulate(flat, nullptr, 1.0f);
    check(leaves(blue, 1.0f), "a write of the alpha alone leaves $color");
    quadOf("0,0,255", "a quad after a model draw shows the colour the draw left");
    front.modulate(flat, green, 1.0f);
    quadOf("0,255,0", "so does one after another colour");
    flat->ColorModulate(0.5f, 0.5f, 0.5f);
    front.modulate(flat, green, 1.0f);
    check(leaves(green, 1.0f), "a colour set in between is written over");
    front.modulate(flat, white, 1.0f);
    check(leaves(white, 1.0f), "a model drawn without a modulation leaves $color and $alpha at 1");
    flat->ColorModulate(own[0], own[1], own[2]);

    for (size_t index = 0; index < scenes.size(); ++index) {
        const Scene& scene = scenes[index];
        std::printf("scene: %s\n", scene.name);
        // A scene's own material loads on a job and a draw with a material still loading is skipped: draw until each path shows something.
        if (scene.probeX >= 0) {
            for (const bool viaStock : {true, false}) {
                for (int attempt = 0; attempt < 40; ++attempt) {
                    const Result warm = viaStock ? run(scene, stockFront, stockHandle, false) : run(scene, front, handle, false);
                    if (pixelAt(warm.color, kTargetSize, scene.probeX, kTargetSize / 2) != Pixel{kClear[0], kClear[1], kClear[2], kClear[3]}) break;
                }
            }
        }
        const Result stock = run(scene, stockFront, stockHandle, false);
        const Result viaServices = run(scene, front, handle, false);
        const Result viaWorker = run(scene, front, handle, true);
        check(stock.color == viaServices.color, "the services' image equals the stock-interface image, byte for byte");
        check(stock.color == viaWorker.color, "a slot filled from a worker thread gives the same image");
        if (scene.glint) {
            check(stock.glint == viaServices.glint, "the glint render target equals the stock-interface one");
            check(stock.glint == viaWorker.glint, "the glint target from a worker thread is the same");
            bool drawn = false;
            for (size_t i = 0; i + 3 < viaServices.glint.size(); i += 4) {
                if (std::memcmp(&viaServices.glint[i], &viaServices.glint[0], 3) != 0) { drawn = true; break; }
            }
            bool nonBlack = false;
            for (size_t i = 0; i + 3 < viaServices.glint.size(); i += 4) nonBlack |= viaServices.glint[i] || viaServices.glint[i + 1] || viaServices.glint[i + 2];
            check(drawn || nonBlack, "the glint quad left colour in the render target");
            const Pixel centre = pixelAt(viaServices.glint, kGlintSize, kGlintSize / 2, kGlintSize / 2);
            std::printf("  glint target centre pixel (read as RGBA): %s\n", describe(centre).c_str());
            check(pixelAt(viaServices.color, kTargetSize, kTargetSize / 4, kTargetSize / 2)[0] == 255, "the eye's own draw after the glint still draws (flat red)");
        } else if (scene.quadAfter) {
            check(describe(pixelAt(viaServices.color, kTargetSize, kTargetSize / 2, kTargetSize / 2)) == "255,0,0", "the model's bones do not move it");
        } else if (scene.flexed) {
            // The CPU flex of the weight stage (sr::accumulateFlexes) says where the second quad's vertices go; the rendered row must start and end there.
            const std::vector<sr::FlexRecord> records(kFlexTarget + 1, flexRecord());
            const std::vector<sr::FlexDelta> deltas = flexDeltas();
            std::vector<sr::MorphDelta> reference(kVerticesPerQuad);
            sr::accumulateFlexes(deltas, records, {{kControllerWeights}, {kControllerDelayed}}, reference);
            const float left = (kQuadCenters[1] + reference[0].position.x - kQuadHalfWidth + 1.0f) * 0.5f * kTargetSize;
            const float right = (kQuadCenters[1] + reference[0].position.x + kQuadHalfWidth + 1.0f) * 0.5f * kTargetSize;
            for (const auto& [what, image] : {std::pair<const char*, const Image&>{"services", viaServices.color}, {"stock-interface", stock.color}}) {
                int first = -1, last = -1;
                for (int x = 0; x < kTargetSize; ++x) {
                    if (describe(pixelAt(image, kTargetSize, x, kTargetSize / 2)) != "255,0,0") continue;
                    if (first < 0) first = x;
                    last = x;
                }
                char detail[160];
                std::snprintf(detail, sizeof detail, "%s: red from %d to %d, the CPU flex gives %.1f to %.1f (shift %.4f)", what, first, last, left, right, reference[0].position.x);
                check(first >= 0 && std::fabs(first - left) <= 1.5f && std::fabs(last + 1 - right) <= 1.5f, "the flexed quad is where the CPU flex puts it", detail);
            }
            check(describe(pixelAt(viaServices.color, kTargetSize, kTargetSize / 4, kTargetSize / 2)) == "10,20,30", "the first range, not drawn, stays clear");
        } else if (scene.material != std::string("g64test/flat")) {
            for (const int x : {kTargetSize / 4, kTargetSize * 3 / 4}) {
                std::printf("  colour stream quad pixel at %d: services %s, stock %s\n", x, describe(pixelAt(viaServices.color, kTargetSize, x, kTargetSize / 2)).c_str(),
                            describe(pixelAt(stock.color, kTargetSize, x, kTargetSize / 2)).c_str());
            }
            check(stock.color == viaWorker.color, "worker image of the colour stream scene");
            // With no light the quads show the colour stream alone: green from its first vertices, red from the vertices the second range starts at.
            const struct { const char* what; int x; Pixel expected; } quads[] = {
                {"the first range shows the first vertex colours (green)", kTargetSize / 4, {0, 255, 0, 255}},
                {"the second range starts at its own vertex colours (red)", kTargetSize * 3 / 4, {255, 0, 0, 255}},
            };
            for (const auto& quad : quads) {
                const Pixel pixel = pixelAt(viaServices.color, kTargetSize, quad.x, kTargetSize / 2);
                check(pixel[0] == quad.expected[0] && pixel[1] == quad.expected[1] && pixel[2] == quad.expected[2], quad.what, describe(pixel));
                check(pixelAt(stock.color, kTargetSize, quad.x, kTargetSize / 2) == pixel, "the stock-interface pixel is the same", describe(pixel));
            }
            check(describe(pixelAt(viaServices.color, kTargetSize, kTargetSize / 2, kTargetSize / 2)) == "10,20,30", "between the quads the clear colour stays");
        } else if (index == 0) {
            check(describe(pixelAt(viaServices.color, kTargetSize, kTargetSize / 4, kTargetSize / 2)) == "255,0,0", "the first quad is red");
            check(describe(pixelAt(viaServices.color, kTargetSize, kTargetSize * 3 / 4, kTargetSize / 2)) == "255,0,0", "the quad reached through a base vertex is red");
            check(describe(pixelAt(viaServices.color, kTargetSize, kTargetSize / 2, kTargetSize / 2)) == "10,20,30", "between the quads the clear colour stays");
        } else {
            check(describe(pixelAt(viaServices.color, kTargetSize, kTargetSize / 4, kTargetSize / 2)) == "10,20,30", "the range that was not drawn is not drawn");
            std::printf("  modulated quad pixel: %s\n", describe(pixelAt(viaServices.color, kTargetSize, kTargetSize * 3 / 4, kTargetSize / 2)).c_str());
            check(describe(pixelAt(viaServices.color, kTargetSize, kTargetSize * 3 / 4, kTargetSize / 2)) == describe(pixelAt(stock.color, kTargetSize, kTargetSize * 3 / 4, kTargetSize / 2)),
                  "the modulated quad has the stock path's colour");
        }
    }

    // The model packer puts every group of a LOD and vertex format into one vertex buffer, so a group of a detailed model starts past
    // vertex 65,536, where the stream of vertex numbers that only the morphing shaders read ends.
    {
        std::printf("scene: a range past vertex 65,536\n");
        constexpr uint32_t kFarBase = 70000;
        const TestGeometry large = makeGeometry(flat, kFarBase, false);
        const sr::GeometryHandle largeHandle = geometryService.createGeometry(large.desc, std::vector<uint8_t>(large.blob));
        const sr::GeometryHandle largeStockHandle = stockFront.createGeometry(large.desc, std::vector<uint8_t>(large.blob));
        for (int wait = 0; wait < 1000 && !geometryService.isResident(largeHandle); ++wait) {
            system->BeginFrame(0.015f);
            system->EndFrame();
            system->SwapBuffers();
            system->Flush(true);
        }
        check(largeHandle != sr::kNoGeometry && geometryService.isResident(largeHandle), "a geometry of 70,004 vertices becomes resident");
        const Scene scene = {"both ranges of a large geometry",
                             [&](sr::SubStream& stream, sr::BindToken bind, sr::GeometryHandle geometryHandle) {
                                 stream.setModelMatrix(kIdentity);
                                 stream.bind(bind);
                                 stream.drawGeometry(geometryHandle, 0, 0, kIndicesPerQuad);
                                 stream.drawGeometry(geometryHandle, kFarBase, kIndicesPerQuad, kIndicesPerQuad);
                             }};
        const Result stock = run(scene, stockFront, largeStockHandle, false);
        const Result viaServices = run(scene, front, largeHandle, false);
        const Result viaWorker = run(scene, front, largeHandle, true);
        check(stock.color == viaServices.color && stock.color == viaWorker.color, "the three paths give the same image");
        check(describe(pixelAt(viaServices.color, kTargetSize, kTargetSize / 4, kTargetSize / 2)) == "255,0,0", "the first quad of the large geometry is red");
        check(describe(pixelAt(viaServices.color, kTargetSize, kTargetSize * 3 / 4, kTargetSize / 2)) == "255,0,0", "the quad whose base vertex lies past 65,536 is drawn",
              describe(pixelAt(viaServices.color, kTargetSize, kTargetSize * 3 / 4, kTargetSize / 2)));
        check(describe(pixelAt(viaServices.color, kTargetSize, kTargetSize / 2, kTargetSize / 2)) == "10,20,30", "between the quads the clear colour stays");
        geometryService.releaseGeometry(largeHandle);
        stockFront.releaseGeometry(largeStockHandle);
    }

    std::printf("stock-interface services\n");
    {
        sr::StockMaterials materials(*system);
        const sr::MaterialInfo info = materials.findMaterial("g64test/flat");
        check(info.material == flat && !info.isError && info.vertexFormat != 0 && !info.translucent && !info.mouthShader, "findMaterial describes the flat material");
        check(materials.findMaterial("g64test/does_not_exist").isError, "a missing material is reported as the error material");
        check(materials.modelMaterialOf(flat) == nullptr, "a material without $modelmaterial keeps its own");

        sr::StockTextures textures(*system);
        check(textures.drawsGlintTarget(), "the glint is drawn into a render target at DX level 90 and up");
        sr::TextureHandle glintTexture = textures.createRenderTarget("_rt_studiotest_service", sr::kGlintTextureSize, sr::kGlintTextureSize);
        check(glintTexture && textures.width(glintTexture) == sr::kGlintTextureSize && textures.height(glintTexture) == sr::kGlintTextureSize, "createRenderTarget makes a 32x32 target");
        check(textures.findTexture("_rt_studiotest_service") == glintTexture, "findTexture finds it by name");
        check(textures.findTexture("vgui/black") != nullptr, "findTexture finds the black texture the glint falls back to");
        struct Fill final : sr::TextureFill {
            void fill(uint8_t* bits, int width, int height, int pitchBytes) override {
                ++calls;
                size = width * height;
                for (int row = 0; row < height; ++row) std::memset(bits + static_cast<size_t>(row) * pitchBytes, 0x80, static_cast<size_t>(width) * 4);
            }
            int calls = 0;
            int size = 0;
        } fill;
        sr::TextureHandle procedural = textures.createProceduralTexture("_rt_studiotest_proc", "Model textures", sr::kGlintTextureSize, sr::kGlintTextureSize, 0x300);
        check(procedural != nullptr, "createProceduralTexture");
        if (procedural) {
            textures.setRegenerator(procedural, &fill);
            textures.download(procedural);
            system->Flush(true);
            check(fill.calls >= 1 && fill.size == sr::kGlintTextureSize * sr::kGlintTextureSize, "download runs the regenerator with the texture's size", std::to_string(fill.calls));
            textures.setRegenerator(procedural, nullptr);
        }
        textures.retain(glintTexture);
        textures.release(glintTexture);

        sr::StockDirectPath direct(*system);
        direct.debugMaterial(sr::DebugMaterial::Bones);
        direct.flush();
    }

    std::printf("front\n");
    {
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        ctx->Viewport(0, 0, kTargetSize, kTargetSize);
        setIdentityMatrices(*ctx);
        const float origin[3] = {0.0f, 0.0f, 0.0f};
        constexpr float kRadius = 0.25f;
        const float expectedDiameter = 2.0f * kRadius * kTargetSize * 0.5f;
        const float width = front.pixelWidthOfSphere(origin, kRadius);
        check(std::abs(width - 2.0f * expectedDiameter) < 0.01f, "pixelWidthOfSphere is stock's twice the diameter", std::to_string(width));
        check(std::abs(ctx->ComputePixelDiameterOfSphere(Vector(0, 0, 0), kRadius) - expectedDiameter) < 0.01f, "ComputePixelDiameterOfSphere", std::to_string(expectedDiameter));
        auto* data = static_cast<unsigned char*>(front.allocFrameData(64, 16));
        check(data != nullptr && (reinterpret_cast<uintptr_t>(data) & 15) == 0, "allocFrameData returns aligned memory");
        const uint64_t recording = front.recordingFrame();
        // What a frame draws is freed when completedFrame reaches its number: never while the frame is recorded or drawn.
        check(front.completedFrame() < recording, "the frame being recorded is not completed", std::to_string(front.completedFrame()) + " < " + std::to_string(recording));
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
        for (int i = 0; i < 2000 && front.completedFrame() < recording; ++i) Sleep(1);   // the render thread's
        check(front.completedFrame() >= recording, "completedFrame reaches the frame once it is drawn", std::to_string(front.completedFrame()) + " >= " + std::to_string(recording));
    }

    geometryService.releaseGeometry(handle);
    stockFront.releaseGeometry(stockHandle);
    system->Flush(true);
    std::printf(g_failures ? "studiotest: %d FAILURES\n" : "studiotest: PASSED (0 failures)\n", g_failures);
    return g_failures ? 1 : 0;
}
