// The offline test of the skybox's coverage (docs/skybox-coverage.md), a part of drawtest: a 3D skybox and a main view over it as the
// engine draws them, from a camera that moves and turns every frame, drawn with gfx_sky_coverage on and off.
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "far_impostor_test.h"
#include "immediate_context.h"
#include "material.h"
#include "queued_context.h"
#include "queued_mesh.h"
#include "render_queue.h"

extern "C" void Sa12SetSkyCoverage(bool on);
extern "C" void Sa12SkyCoverageStats(uint64_t* skies, uint64_t* masked, uint64_t* covering, uint64_t* takenOut, char* lastEnd, int size);

namespace skycoveragetest {

using namespace g64ms;

struct Parts {
    RenderContext& executor;
    ImmediateContext& context;
    TextureServices& textures;
    OcclusionQueries& queries;
    ToneMapping& toneMapping;
    IShaderDevice& device;
    Material& wall;         // solid world material
    Material& fence;        // alpha tested, lightmapped
    Material& depthOnly;    // writes depth and no colour
    Material& counted;      // the game's for counting the pixels of a sprite: neither depth nor colour
    const std::vector<Material*>& props;
    int width, height;
};

using Corners = std::array<std::array<float, 3>, 4>;    // clockwise seen from the front

struct Stats {
    uint64_t skies = 0, masked = 0, covering = 0, takenOut = 0;
    std::string lastEnd;
    static Stats now() {
        Stats s;
        char why[160] = {};
        Sa12SkyCoverageStats(&s.skies, &s.masked, &s.covering, &s.takenOut, why, sizeof why);
        s.lastEnd = why;
        return s;
    }
};

class Test {
public:
    // What a frame does between the skybox and the main view, or in them, that may end the hold.
    // SkyFaces is the game's order: right after the clear it draws the map's sky brushes, depth only, all round and behind the world.
    enum class Twist { None, SkyFaces, CountedInSky, StencilInSky, SkyOnly, NoClear };
    static constexpr int kFrames = 24;
    // The world's meshes reach the graphics card in the first frame, between its skybox and its main view: that ends the hold.
    static constexpr int kMaskedFrames = kFrames - 1;

    explicit Test(const Parts& parts) : parts_(parts) {}

    std::vector<std::vector<uint8_t>> run(bool coverage, BufferExecutor* workers, Twist twist = Twist::None) {
        Sa12SetSkyCoverage(coverage);
        parts_.device.Present();    // the option is taken at a frame's start
        parts_.context.setRenderTarget(0, 0);
        parts_.context.setViewport({0, 0, parts_.width, parts_.height});
        RenderQueue queue({&parts_.executor, 2, true, workers});
        QueuedRenderContext context({queue, parts_.executor, parts_.textures, parts_.queries, parts_.toneMapping, parts_.width, parts_.height});
        // The world: a ground, a house's front and side, a far wall partly behind the depth-only panel, a wall seen from behind.
        const Meshes meshes{
            worldMesh(context, parts_.wall, {{{{-900, -60, -900}, {900, -60, -900}, {900, -60, 100}, {-900, -60, 100}}}}),
            worldMesh(context, parts_.wall, {{{{-160, 90, -300}, {40, 90, -300}, {40, -60, -300}, {-160, -60, -300}}},
                                             {{{40, 90, -300}, {40, 90, -500}, {40, -60, -500}, {40, -60, -300}}}}),
            worldMesh(context, parts_.fence, {{{{60, 60, -250}, {200, 60, -250}, {200, -60, -250}, {60, -60, -250}}}}),
            worldMesh(context, parts_.depthOnly, {{{{120, 160, -350}, {260, 160, -350}, {260, 0, -350}, {120, 0, -350}}}}),
            worldMesh(context, parts_.wall, {{{{90, 200, -600}, {500, 140, -700}, {500, -60, -700}, {90, -60, -600}}},
                                             {{{-300, 200, -200}, {-300, 200, -400}, {-300, -60, -400}, {-300, -60, -200}}}}),
            worldMesh(context, parts_.wall, {{{{-60, 40, -120}, {-20, 40, -120}, {-20, -20, -120}, {-60, -20, -120}}}}),
            // The sky brushes: a box about the whole map, seen from inside. The ground and the far wall reach out of it.
            worldMesh(context, parts_.depthOnly, {{{{-800, 300, -650}, {800, 300, -650}, {800, -500, -650}, {-800, -500, -650}}},
                                                  {{{800, 300, -650}, {800, 300, 800}, {800, -500, 800}, {800, -500, -650}}},
                                                  {{{800, 300, 800}, {-800, 300, 800}, {-800, -500, 800}, {800, -500, 800}}},
                                                  {{{-800, 300, 800}, {-800, 300, -650}, {-800, -500, -650}, {-800, -500, 800}}},
                                                  {{{-800, 300, 800}, {800, 300, 800}, {800, 300, -650}, {-800, 300, -650}}},
                                                  {{{-800, -500, -650}, {800, -500, -650}, {800, -500, 800}, {-800, -500, 800}}}}),
            propMesh(context),
        };
        const OcclusionQueryObjectHandle_t query = context.CreateOcclusionQueryObject();
        context.endFrame();
        context.finish();
        std::vector<std::vector<uint8_t>> frames;
        counts_.clear();
        for (int frame = 0; frame < kFrames; ++frame) {
            drawSky(context, meshes, frame, twist, query);
            if (twist != Twist::SkyOnly) drawMain(context, meshes, frame, twist);
            context.endFrame();
            context.finish();
            frames.emplace_back(static_cast<size_t>(parts_.width) * static_cast<size_t>(parts_.height) * 4);
            parts_.device.Present();
            parts_.context.readPixels(0, 0, parts_.width, parts_.height, frames.back().data());
            if (twist != Twist::CountedInSky) continue;
            context.OcclusionQuery_GetNumPixelsRendered(query);     // has the render thread take the result in
            context.finish();
            counts_.push_back(context.OcclusionQuery_GetNumPixelsRendered(query));
        }
        for (IMesh* mesh : meshes.all()) context.DestroyStaticMesh(mesh);
        context.DestroyOcclusionQueryObject(query);
        context.finish();
        Sa12SetSkyCoverage(false);
        return frames;
    }
    // The pixels counted in each frame of the last run with CountedInSky.
    const std::vector<int>& counts() const { return counts_; }

private:
    struct Drawn {
        IMesh* mesh = nullptr;
        std::vector<uint16_t> indices;
    };
    struct Meshes {
        Drawn ground, house, fence, panel, far_, pane, skyFaces;
        IMesh* prop;
        std::vector<IMesh*> all() const { return {ground.mesh, house.mesh, fence.mesh, panel.mesh, far_.mesh, pane.mesh, skyFaces.mesh, prop}; }
    };

    static g64ms::IMaterial* handle(Material& material) { return static_cast<g64ms::IMaterial*>(&material); }

    Drawn worldMesh(QueuedRenderContext& context, Material& material, const std::vector<Corners>& quads) const {
        const VertexFormat_t format = material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
        Drawn out;
        out.mesh = context.CreateStaticMesh(format, "drawtest", handle(material));
        MeshDesc_t desc;
        const int vertices = static_cast<int>(quads.size()) * 4;
        out.mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
        out.mesh->LockMesh(vertices, 0, desc);
        constexpr float kTexels[4][2] = {{0, 0}, {3, 0}, {3, 3}, {0, 3}};
        for (int vertex = 0; vertex < vertices; ++vertex) {
            const auto at = [vertex](auto* base, int stride) { return reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(base) + vertex * stride); };
            std::memcpy(at(desc.m_pPosition, desc.m_VertexSize_Position), quads[static_cast<size_t>(vertex) / 4][static_cast<size_t>(vertex) % 4].data(), 3 * sizeof(float));
            constexpr float kNormal[3] = {0, 0, 1};
            if (desc.m_VertexSize_Normal) std::memcpy(at(desc.m_pNormal, desc.m_VertexSize_Normal), kNormal, sizeof kNormal);
            if (desc.m_VertexSize_Color) std::memset(at(desc.m_pColor, desc.m_VertexSize_Color), 0xFF, 4);
            for (int t = 0; t < 2; ++t)
                if (desc.m_VertexSize_TexCoord[t]) std::memcpy(at(desc.m_pTexCoord[t], desc.m_VertexSize_TexCoord[t]), kTexels[vertex % 4], sizeof kTexels[0]);
        }
        out.mesh->UnlockMesh(vertices, 0, desc);
        for (int quad = 0; quad < vertices / 4; ++quad)
            for (const int corner : {0, 1, 2, 0, 2, 3}) out.indices.push_back(static_cast<uint16_t>(quad * 4 + corner));
        return out;
    }
    IMesh* propMesh(QueuedRenderContext& context) const {
        const VertexFormat_t format = parts_.props[0]->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
        IMesh* mesh = context.CreateStaticMesh(format, "drawtest", handle(*parts_.props[0]));
        farimpostortest::fillBoxMesh(*mesh, format);
        context.Bind(handle(*parts_.props[0]), nullptr);
        mesh->Draw();       // uploaded in a frame of its own
        return mesh;
    }

    void setView(QueuedRenderContext& context, int frame, float scale, double nearPlane, double farPlane) const {
        const float t = static_cast<float>(frame);
        context.Viewport(0, 0, parts_.width, parts_.height);
        context.MatrixMode(MATERIAL_PROJECTION);
        context.LoadIdentity();
        context.PerspectiveX(90.0, static_cast<double>(parts_.width) / parts_.height, nearPlane, farPlane);
        context.MatrixMode(MATERIAL_VIEW);
        context.LoadIdentity();
        context.Rotate(9.0f * t - 90.0f, 0.0f, 1.0f, 0.0f);
        context.Rotate(3.0f * static_cast<float>(frame % 5) - 6.0f, 1.0f, 0.0f, 0.0f);
        context.Translate((-40.0f + 7.0f * t) * -scale, -2.0f * t * scale, 5.0f * t * scale);
        context.MatrixMode(MATERIAL_MODEL);
        context.LoadIdentity();
        context.DisableAllLocalLights();
        context.SetNumBoneWeights(0);
    }
    void drawWorld(QueuedRenderContext& context, Material& material, const Drawn& drawn) const {
        context.Bind(handle(material), nullptr);
        IMesh* mesh = context.GetDynamicMesh(false, drawn.mesh, nullptr, nullptr);
        MeshDesc_t desc;
        const int count = static_cast<int>(drawn.indices.size());
        mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
        mesh->LockMesh(0, count, desc);
        for (int i = 0; i < count; ++i) desc.m_pIndices[i] = static_cast<unsigned short>(drawn.indices[static_cast<size_t>(i)] + desc.m_nFirstVertex);
        mesh->UnlockMesh(0, count, desc);
        mesh->Draw();
    }
    void drawFaded(QueuedRenderContext& context, const Drawn& drawn) const {
        parts_.wall.AlphaModulate(0.4f);
        drawWorld(context, parts_.wall, drawn);
        parts_.wall.AlphaModulate(1.0f);
    }
    // A ring of boxes round the eye; every third is alpha tested.
    void drawProps(QueuedRenderContext& context, IMesh* mesh, int count, float radius, float size) const {
        for (int i = 0; i < count; ++i) {
            Material& material = *parts_.props[static_cast<size_t>(i) % parts_.props.size()];
            context.Bind(handle(material), nullptr);
            Vector4D cube[6];
            for (int side = 0; side < 6; ++side) cube[side].Init(0.2f + 0.12f * static_cast<float>(side), 0.5f, 0.3f + 0.05f * static_cast<float>(i % 9), 1.0f);
            context.SetAmbientLightCube(cube);
            const float turn = 6.2831853f * static_cast<float>(i) / static_cast<float>(count);
            context.LoadIdentity();
            context.Translate(radius * std::sin(turn), size * (0.3f * static_cast<float>(i % 4) - 0.3f), -radius * std::cos(turn));
            context.Scale(size, 2.0f * size, size);
            mesh->Draw();
        }
        context.LoadIdentity();
    }
    // The 3D skybox: CSkyboxView's near and far plane, the eye scaled down, buildings all round and a faded pane among them.
    void drawSky(QueuedRenderContext& context, const Meshes& meshes, int frame, Twist twist, OcclusionQueryObjectHandle_t query) const {
        context.ClearColor4ub(60, 90, 200, 255);
        setView(context, frame, 1.0f / 16.0f, 2.0, 1.732050807569 * 32768.0);
        context.ClearBuffers(true, true, true);
        drawWorld(context, parts_.wall, meshes.ground);
        if (twist == Twist::StencilInSky) context.SetStencilEnable(true);
        drawProps(context, meshes.prop, 180, 400.0f, 24.0f);
        if (twist == Twist::StencilInSky) context.SetStencilEnable(false);
        drawFaded(context, meshes.far_);
        if (twist == Twist::CountedInSky) {     // as the sun and sprites are, at the end of the skybox's view
            context.BeginOcclusionQueryDrawing(query);
            drawWorld(context, parts_.counted, meshes.far_);
            drawWorld(context, parts_.counted, meshes.house);
            context.EndOcclusionQueryDrawing(query);
        }
    }
    void drawMain(QueuedRenderContext& context, const Meshes& meshes, int frame, Twist twist) const {
        setView(context, frame, 1.0f, 4.0, 8000.0);
        if (twist != Twist::NoClear) context.ClearBuffers(false, true, false);
        if (twist == Twist::SkyFaces) drawWorld(context, parts_.depthOnly, meshes.skyFaces);
        drawWorld(context, parts_.wall, meshes.ground);
        drawFaded(context, meshes.pane);
        drawWorld(context, parts_.wall, meshes.house);
        drawWorld(context, parts_.fence, meshes.fence);
        drawWorld(context, parts_.depthOnly, meshes.panel);
        drawWorld(context, parts_.wall, meshes.far_);
        drawProps(context, meshes.prop, 150, 220.0f, 14.0f);
        drawFaded(context, meshes.pane);
    }

    Parts parts_;
    std::vector<int> counts_;
};

}   // namespace skycoveragetest
