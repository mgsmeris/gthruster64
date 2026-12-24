// The offline test of the far impostors (docs/impostors.md), a part of drawtest: a field of small props with depth, drawn as models
// and as pictures by the same frames, the camera standing, turning and moving.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "far_impostors.h"
#include "immediate_context.h"
#include "material.h"
#include "queued_context.h"
#include "queued_mesh.h"
#include "render_queue.h"

extern "C" void Sa12SetFarImpostors(bool on);
extern "C" bool Sa12FarImpostorsReady();
extern "C" void Sa12FarImpostorBegin(const impostor::Capture* capture);
extern "C" void Sa12FarImpostorEnd(uint32_t meshDraws);
extern "C" void Sa12FarImpostorStats(uint64_t* taken, uint64_t* failed, uint64_t* drawn, uint64_t* batches);
extern "C" void Sa12SetAaMethod(int method);

namespace farimpostortest {

using namespace g64ms;

struct Parts {
    RenderContext& executor;
    ImmediateContext& context;
    TextureServices& textures;
    OcclusionQueries& queries;
    ToneMapping& toneMapping;
    IShaderDevice& device;
    const std::vector<Material*>& materials;    // the props'
    Material& wall;
    int width, height;
    std::function<uint64_t()> drawCalls;
};

struct Prop {
    float x, y, z, size, turn;      // a box of `size` units, turned about y
};

struct Frame {
    float eyeX = 0.0f, yaw = 0.0f;
    std::vector<uint8_t> pixels;
    uint64_t drawCalls = 0;
    int pictures = 0;
};

// A unit box about the origin: six faces of a mesh in `format`, each with its normal.
inline void fillBoxMesh(IMesh& mesh, VertexFormat_t format) {
    constexpr int kFaces = 6, kCorners = 4, kIndices = 6;
    constexpr int kFaceIndices[kIndices] = {0, 1, 2, 0, 2, 3};
    MeshDesc_t desc;
    mesh.SetPrimitiveType(MATERIAL_TRIANGLES);
    mesh.LockMesh(kFaces * kCorners, kFaces * kIndices, desc);
    const auto at = [](auto* base, int vertex, int stride) { return reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(base) + static_cast<size_t>(vertex) * static_cast<size_t>(stride)); };
    for (int face = 0; face < kFaces; ++face) {
        const int axis = face / 2, u = (axis + 1) % 3, v = (axis + 2) % 3;
        const float side = face % 2 ? 0.5f : -0.5f;
        for (int corner = 0; corner < kCorners; ++corner) {
            const int vertex = face * kCorners + corner;
            const float s = corner == 1 || corner == 2 ? 1.0f : 0.0f, t = corner >= 2 ? 1.0f : 0.0f;
            float* position = at(desc.m_pPosition, vertex, desc.m_VertexSize_Position);
            position[axis] = side;
            position[u] = side > 0.0f ? s - 0.5f : 0.5f - s;
            position[v] = t - 0.5f;
            if (desc.m_pBoneWeight) std::memset(at(desc.m_pBoneWeight, vertex, desc.m_VertexSize_BoneWeight), 0, sizeof(float) * static_cast<size_t>(desc.m_NumBoneWeights));
            if (desc.m_pBoneMatrixIndex) std::memset(at(desc.m_pBoneMatrixIndex, vertex, desc.m_VertexSize_BoneMatrixIndex), 0, 4);
            if (format & VERTEX_NORMAL) {
                float* normal = at(desc.m_pNormal, vertex, desc.m_VertexSize_Normal);
                normal[axis] = 2.0f * side;
                normal[u] = normal[v] = 0.0f;
            }
            if (desc.m_VertexSize_TexCoord[0]) {
                float* texel = at(desc.m_pTexCoord[0], vertex, desc.m_VertexSize_TexCoord[0]);
                texel[0] = s;
                texel[1] = t;
            }
            if (desc.m_VertexSize_Color) *reinterpret_cast<uint32_t*>(at(desc.m_pColor, vertex, desc.m_VertexSize_Color)) = ~0u;
        }
        for (int i = 0; i < kIndices; ++i)
            desc.m_pIndices[face * kIndices + i] = static_cast<unsigned short>(desc.m_nFirstVertex + face * kCorners + kFaceIndices[i]);
    }
    mesh.UnlockMesh(kFaces * kCorners, kFaces * kIndices, desc);
}

struct Picture {
    size_t propPixels = 0;          // in either image
    double meanDifference = 0.0;    // over them, of 255
    double colourDrift = 0.0;       // between the mean colours of the two images
    double coverage = 0.0;          // the prop pixels with pictures over those with models
};

class Test {
public:
    enum class Draw { WallOnly, Models, Pictures };
    static constexpr int kProps = 420, kStandFrames = 45, kTurnFrames = 6, kMoveFrames = 40;
    static constexpr float kStep = 6.0f;        // units a moving frame
    static constexpr float kWallDistance = 1500.0f;

    explicit Test(const Parts& parts) : parts_(parts) {
        // Boxes of 6 to 27 pixels, 600 to 2400 units away, spread over the view.
        const float focal = 0.5f * static_cast<float>(parts.width);
        for (int i = 0; i < kProps; ++i) {
            const float distance = 600.0f + 1800.0f * static_cast<float>(i * 37 % kProps) / kProps;
            const float pixels = 6.0f + 21.0f * static_cast<float>(i * 53 % kProps) / kProps;
            const float column = (static_cast<float>(i % 28) + 0.5f) / 28.0f * 1.7f - 0.85f, row = (static_cast<float>(i / 28) + 0.5f) / 15.0f * 1.2f - 0.6f;
            props_.push_back({column * distance, row * distance, -distance, pixels * distance / (focal * std::sqrt(3.0f) * 1.2f), static_cast<float>(i * 29 % 90)});
        }
    }

    // The frames of the camera's path.
    std::vector<Frame> run(Draw what, BufferExecutor* workers) {
        const bool impostors = what == Draw::Pictures;
        Sa12SetFarImpostors(impostors);
        while (impostors && !Sa12FarImpostorsReady()) parts_.device.Present();
        parts_.context.setRenderTarget(0, 0);
        parts_.context.setViewport({0, 0, parts_.width, parts_.height});
        RenderQueue queue({&parts_.executor, 2, true, workers});
        QueuedRenderContext context({queue, parts_.executor, parts_.textures, parts_.queries, parts_.toneMapping, parts_.width, parts_.height});
        FarImpostors pictures;
        std::vector<QueuedMesh*> meshes;
        for (Material* material : parts_.materials) {
            const VertexFormat_t format = material->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
            IMesh* mesh = context.CreateStaticMesh(format, "drawtest", static_cast<g64ms::IMaterial*>(material));
            fillBoxMesh(*mesh, format);
            meshes.push_back(static_cast<QueuedMesh*>(mesh));
            context.Bind(static_cast<g64ms::IMaterial*>(material), nullptr);
            mesh->Draw();       // uploaded in a frame of its own: no run keeps a static mesh write
        }
        context.endFrame();
        context.finish();
        std::vector<Frame> frames;
        for (int i = 0; i < kStandFrames + kTurnFrames + kMoveFrames; ++i) {
            Frame frame;
            if (i >= kStandFrames) frame.yaw = 2.0f * static_cast<float>((std::min)(i - kStandFrames + 1, kTurnFrames));
            if (i >= kStandFrames + kTurnFrames) frame.eyeX = kStep * static_cast<float>(i - kStandFrames - kTurnFrames + 1);
            const uint64_t before = parts_.drawCalls();
            record(queue, context, pictures, meshes, frame, what);
            context.endFrame();
            context.finish();
            frame.pixels.resize(static_cast<size_t>(parts_.width) * static_cast<size_t>(parts_.height) * 4);
            parts_.context.readPixels(0, 0, parts_.width, parts_.height, frame.pixels.data());
            frame.drawCalls = parts_.drawCalls() - before;
            parts_.device.Present();
            frames.push_back(std::move(frame));
        }
        for (QueuedMesh* mesh : meshes) context.DestroyStaticMesh(mesh);
        context.finish();
        Sa12SetFarImpostors(false);
        return frames;
    }

    // `wall`: the same frame without props, which tells their pixels from the rest.
    static Picture compare(const Frame& wall, const Frame& models, const Frame& pictures) {
        Picture out;
        size_t inModels = 0, inPictures = 0;
        double difference = 0.0, sums[2][3] = {};
        for (size_t i = 0; i < models.pixels.size(); i += 4) {
            const uint8_t *a = &models.pixels[i], *b = &pictures.pixels[i];
            const auto shown = [w = &wall.pixels[i]](const uint8_t* p) { return std::memcmp(p, w, 3) != 0; };
            inModels += shown(a);
            inPictures += shown(b);
            if (!shown(a) && !shown(b)) continue;
            ++out.propPixels;
            for (int c = 0; c < 3; ++c) {
                difference += std::abs(a[c] - b[c]);
                sums[0][c] += a[c];
                sums[1][c] += b[c];
            }
        }
        const double pixels = static_cast<double>((std::max<size_t>)(out.propPixels, 1));
        out.meanDifference = difference / (3.0 * pixels);
        for (int c = 0; c < 3; ++c) out.colourDrift = (std::max)(out.colourDrift, std::fabs(sums[0][c] - sums[1][c]) / pixels);
        out.coverage = static_cast<double>(inPictures) / static_cast<double>((std::max<size_t>)(inModels, 1));
        return out;
    }

private:
    struct PropDraw {
        QueuedMesh* mesh;
        impostor::Capture capture;
    };
    // A prop's slot as the studio services replay it.
    static void runProp(void*, const void* payload) {
        const auto* draw = static_cast<const PropDraw*>(payload);
        if (draw->capture.stamp) Sa12FarImpostorBegin(&draw->capture);
        draw->mesh->backing()->Draw();
        if (draw->capture.stamp) Sa12FarImpostorEnd(1);
    }

    void record(RenderQueue& queue, QueuedRenderContext& context, FarImpostors& pictures, const std::vector<QueuedMesh*>& meshes, Frame& frame, Draw what) const {
        context.Viewport(0, 0, parts_.width, parts_.height);
        context.ClearColor4ub(255, 0, 255, 255);
        context.ClearBuffers(true, true, false);
        context.MatrixMode(MATERIAL_PROJECTION);
        context.LoadIdentity();
        context.PerspectiveX(90.0, static_cast<double>(parts_.width) / parts_.height, 4.0, 8000.0);
        context.MatrixMode(MATERIAL_VIEW);
        context.LoadIdentity();
        context.Rotate(frame.yaw, 0.0f, 1.0f, 0.0f);
        context.Translate(-frame.eyeX, 0.0f, 0.0f);
        context.DisableAllLocalLights();
        context.SetNumBoneWeights(0);
        context.MatrixMode(MATERIAL_MODEL);
        for (size_t i = 0; what != Draw::WallOnly && i < props_.size(); ++i) {
            const Prop& p = props_[i];
            const float turn = p.turn * 3.14159265f / 180.0f, c = std::cos(turn) * p.size, s = std::sin(turn) * p.size;
            sr::PropPicture prop{{-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f}, {{c, 0, s, p.x}, {0, p.size, 0, p.y}, {-s, 0, c, p.z}}, i + 1, 1};
            if (what == Draw::Pictures && pictures.drawProp(queue, context, prop)) {
                ++frame.pictures;
                continue;
            }
            const size_t m = i % meshes.size();
            context.Bind(static_cast<g64ms::IMaterial*>(parts_.materials[m]), nullptr);
            Vector4D cube[6];
            for (int side = 0; side < 6; ++side) cube[side].Init(0.25f + 0.1f * static_cast<float>(side), 0.5f, 0.35f + 0.05f * static_cast<float>(i % 7), 1.0f);
            context.SetAmbientLightCube(cube);
            matrix3x4_t matrix;
            std::memcpy(&matrix, prop.modelToWorld, sizeof matrix);
            context.LoadMatrix(matrix);
            const impostor::Capture capture = pictures.slotCapture(queue.recording(), FarImpostors::Materials::Plain);
            auto* draw = queue.recording().append<PropDraw>(&runProp, CommandKind::State);     // as a slot: the pictures need not go first
            queue.recording().markLast(CommandKind::Draw);
            *draw = {meshes[m], capture};
            pictures.endProp();
        }
        // a wall across the field, drawn last: it hides the props behind it, and those before it stand in front
        context.LoadIdentity();
        context.Bind(static_cast<g64ms::IMaterial*>(&parts_.wall), nullptr);
        context.Translate(0.0f, 0.0f, -kWallDistance);
        drawQuadInMesh(*context.GetDynamicMesh(true, nullptr, nullptr, nullptr), parts_.wall.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED, -500.0f, -400.0f, 1000.0f, 800.0f);
    }

    Parts parts_;
    std::vector<Prop> props_;
};

}   // namespace farimpostortest
