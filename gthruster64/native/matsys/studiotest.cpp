// The renderer's studiorender services against the stock-interface path (docs/studiorender-rewrite.md 4.1): the same draws are
// recorded into ordered slots of G64StudioServices001 (executed by the render thread) and carried out at once on the material system's
// render context by the stream the stock-interface path of studiorender.dll uses, into one render target each. The two images must be
// equal, byte for byte, and must show what the draws describe.
// Usage: studiotest <mode> [bin dir]   mode 1 queued inline, 2 queued threaded (mode 0 has no render queue: the services are not served).
#include <windows.h>

#include <array>
#include <chrono>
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
#include "../sr/context_stream.h"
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

// Two quads in one geometry: the vertices of the second are reached through a base vertex of four, the way the model packer addresses the
// groups of a shared buffer. Positions are clip space, so the matrices stay the identity.
struct TestGeometry {
    std::vector<float> positions;    // three floats per vertex
    std::vector<uint16_t> indices;   // relative to the base vertex of their range
    sr::VertexLayout layout;
    sr::GeometryDesc desc;
    std::vector<uint8_t> blob;
};

TestGeometry makeGeometry(g64ms::IMaterial* material) {
    TestGeometry g;
    for (const float centerX : kQuadCenters) {
        const float corners[kVerticesPerQuad][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        for (const auto& corner : corners) {
            g.positions.insert(g.positions.end(), {centerX + corner[0] * kQuadHalfWidth, corner[1] * kQuadHalfHeight, 0.0f});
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
    g.blob.assign(g.desc.indexOffset + g.indices.size() * sizeof(uint16_t), 0);
    for (uint32_t v = 0; v < g.desc.vertexCount; ++v) {
        std::memcpy(g.blob.data() + static_cast<size_t>(v) * g.layout.stride + static_cast<size_t>(g.layout.position), &g.positions[v * 3], sizeof(float) * 3);
    }
    std::memcpy(g.blob.data() + g.desc.indexOffset, g.indices.data(), g.indices.size() * sizeof(uint16_t));
    return g;
}

// The stock-interface path's host: binds with the material's own calls and puts what it changed back, draws static meshes it builds
// from the geometry the same way the services do (vertices once, the indices of the range moved by the base vertex).
class StockHost final : public sr::StreamHost {
public:
    StockHost(g64ms::IMaterialSystem& system, const TestGeometry& geometry) : system_(system), geometry_(geometry) {
        auto* tree = new ::KeyValues("EyeGlint");
        glint_ = system.CreateMaterial("___glintbuildmaterial_stock", reinterpret_cast<g64ms::KeyValues*>(tree));
    }

    void bind(g64ms::IMatRenderContext& context, sr::BindToken token, const sr::DrawConstants& constants) override {
        auto* material = reinterpret_cast<g64ms::IMaterial*>(token.value);
        if (constants.modulated()) {
            material->ColorModulate(constants.color[0], constants.color[1], constants.color[2]);
            material->AlphaModulate(constants.color[3]);
            modulated_ = material;
        }
        bound_ = material;
        context.Bind(material, nullptr);
    }
    void unbind(g64ms::IMatRenderContext&) override {
        if (modulated_) {
            modulated_->ColorModulate(1.0f, 0.0f, 0.0f);    // the test material's own $color
            modulated_->AlphaModulate(1.0f);
        }
        modulated_ = nullptr;
    }
    void drawGeometry(g64ms::IMatRenderContext& context, sr::GeometryHandle, uint32_t baseVertex, uint32_t firstIndex, uint32_t indexCount,
                      const sr::ColorStream*) override {
        const uint64_t key = (static_cast<uint64_t>(baseVertex) << 40) ^ (static_cast<uint64_t>(firstIndex) << 20) ^ indexCount;
        ::IMesh*& mesh = meshes_[key];
        if (!mesh) {
            mesh = context.CreateStaticMesh(bound_->GetVertexFormat(), "Other textures", bound_);
            MeshDesc_t desc;
            mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
            mesh->LockMesh(static_cast<int>(geometry_.desc.vertexCount), static_cast<int>(indexCount), desc);
            for (uint32_t v = 0; v < geometry_.desc.vertexCount && desc.m_pPosition; ++v) {
                auto* position = reinterpret_cast<float*>(reinterpret_cast<unsigned char*>(desc.m_pPosition) + static_cast<size_t>(v) * desc.m_VertexSize_Position);
                std::memcpy(position, &geometry_.positions[v * 3], sizeof(float) * 3);
            }
            for (uint32_t i = 0; i < indexCount; ++i) desc.m_pIndices[i] = static_cast<unsigned short>(geometry_.indices[firstIndex + i] + baseVertex);
            mesh->UnlockMesh(static_cast<int>(geometry_.desc.vertexCount), static_cast<int>(indexCount), desc);
        }
        mesh->Draw(0, static_cast<int>(indexCount));
    }
    g64ms::IMaterial* glintMaterial() override { return glint_; }
    void uploadGlintImage(sr::TextureHandle, const uint8_t*) override {}

    void destroyMeshes(g64ms::IMatRenderContext& context) {
        for (auto& entry : meshes_) context.DestroyStaticMesh(entry.second);
        meshes_.clear();
    }

private:
    g64ms::IMaterialSystem& system_;
    const TestGeometry& geometry_;
    g64ms::IMaterial* glint_ = nullptr;
    g64ms::IMaterial* bound_ = nullptr;
    g64ms::IMaterial* modulated_ = nullptr;
    std::map<uint64_t, ::IMesh*> meshes_;
};

constexpr sr::BoneMatrix kIdentity = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};

struct Scene {
    const char* name;
    // Records the draws of one model; `bind` is the token of the material on the path being run.
    std::function<void(sr::SubStream&, sr::BindToken bind, sr::GeometryHandle geometry)> record;
    bool glint = false;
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
    check(services && services->front && services->geometry, "G64StudioServices001 is served in the queued modes");
    if (!services) return 1;
    sr::RenderFront& front = *services->front;
    sr::GeometryService& geometryService = *services->geometry;
    check(front.recordsAsynchronously(), "the renderer's front records asynchronously");

    g64ms::IMaterial* flat = system->FindMaterial("g64test/flat", "Other textures", true, nullptr);
    check(flat && !flat->IsErrorMaterial(), "the flat test material loads");
    if (!flat) return 1;
    g64ms::ITexture* target = system->CreateNamedRenderTargetTextureEx("_rt_studiotest", kTargetSize, kTargetSize, RT_SIZE_NO_CHANGE, IMAGE_FORMAT_RGBA8888);
    g64ms::ITexture* glintTarget = system->CreateNamedRenderTargetTextureEx("_rt_studiotest_glint", kGlintSize, kGlintSize, RT_SIZE_NO_CHANGE, IMAGE_FORMAT_BGRA8888);
    check(target && glintTarget, "the render targets are made");

    const TestGeometry geometry = makeGeometry(flat);
    const sr::GeometryHandle handle = geometryService.createGeometry(geometry.desc, std::vector<uint8_t>(geometry.blob));
    check(handle != sr::kNoGeometry, "createGeometry returns a handle");
    StockHost stockHost(*system, geometry);

    // One glint quad over the whole target; the glint shader decides what it leaves of the colour.
    const sr::GlintVertex glintQuad[sr::kGlintVerticesPerQuad] = {
        {{-1, -1, 0}, {0, 0}, {16, 16}, {1, 0.5f, 0.25f}},
        {{1, -1, 0}, {32, 0}, {16, 16}, {1, 0.5f, 0.25f}},
        {{1, 1, 0}, {32, 32}, {16, 16}, {1, 0.5f, 0.25f}},
        {{-1, 1, 0}, {0, 32}, {16, 16}, {1, 0.5f, 0.25f}},
    };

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
    };

    struct Result {
        Image color;
        Image glint;
    };
    // `services` true records into slots (the second scene from another thread); false carries the draws out at once.
    const auto run = [&](const Scene& scene, bool throughServices, bool fromWorker) {
        Result result;
        system->BeginFrame(0.015f);
        g64ms::IMatRenderContext* ctx = system->GetRenderContext();
        ctx->BeginRender();
        ctx->SetRenderTarget(target);
        ctx->Viewport(0, 0, kTargetSize, kTargetSize);
        ctx->ClearColor4ub(kClear[0], kClear[1], kClear[2], kClear[3]);
        ctx->ClearBuffers(true, true, false);
        setIdentityMatrices(*ctx);
        if (throughServices) {
            const sr::BindToken token = front.prepareBind(flat, nullptr);
            const sr::OrderedSlot slot = front.reserveOrdered();
            const auto record = [&] {
                if (fromWorker) std::this_thread::sleep_for(std::chrono::milliseconds(30));
                sr::SubStream* stream = front.openSubStream(slot);
                scene.record(*stream, token, handle);
                front.closeSubStream(stream);
            };
            std::thread worker;
            if (fromWorker) worker = std::thread(record); else record();
            result.color = readTarget(*ctx, kTargetSize);
            if (worker.joinable()) worker.join();
        } else {
            {
                sr::ContextStream stream(*ctx, stockHost);
                scene.record(stream, sr::BindToken{reinterpret_cast<uint64_t>(flat)}, handle);
            }
            stockHost.destroyMeshes(*ctx);
            result.color = readTarget(*ctx, kTargetSize);
        }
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
        ctx->DrawScreenSpaceQuad(stockHost.glintMaterial());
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
        ctx->Bind(flat, nullptr);
        ::IMesh* mesh = ctx->GetDynamicMesh(true, nullptr, nullptr, flat);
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

    for (size_t index = 0; index < scenes.size(); ++index) {
        const Scene& scene = scenes[index];
        std::printf("scene: %s\n", scene.name);
        const Result stock = run(scene, false, false);
        const Result viaServices = run(scene, true, false);
        const Result viaWorker = run(scene, true, true);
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
        ctx->SetRenderTarget(nullptr);
        ctx->EndRender();
        system->EndFrame();
        system->SwapBuffers();
        system->Flush(true);
        check(front.completedFrame() >= recording, "completedFrame reaches the recorded frame after a flush", std::to_string(front.completedFrame()) + " >= " + std::to_string(recording));
    }

    geometryService.releaseGeometry(handle);
    system->Flush(true);
    std::printf(g_failures ? "studiotest: %d FAILURES\n" : "studiotest: PASSED (0 failures)\n", g_failures);
    return g_failures ? 1 : 0;
}
