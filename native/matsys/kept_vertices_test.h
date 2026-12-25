// The offline test of vertices a dynamic mesh refers to instead of holding (kept_vertices.h), a part of drawtest: batches drawn through
// the queued context with their vertices written, and again with parts of them kept, must give the same picture.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#include "gmod/imatrendercontext.h"
#include "immediate_context.h"
#include "material.h"
#include "queued_context.h"
#include "queued_mesh.h"
#include "render_queue.h"

namespace keptverticestest {

using namespace g64ms;

struct Parts {
    RenderContext& executor;
    ImmediateContext& context;
    TextureServices& textures;
    OcclusionQueries& queries;
    ToneMapping& toneMapping;
    Material& material;     // shows the colour and the texture of a vertex
    int width, height;
};

class Test {
public:
    // What happens to the batch between its last vertex and its draw, or how it is drawn.
    enum class Twist { None, TwoLocks, Range, Rewritten, DrawnTwice, GivenUp };

    explicit Test(const Parts& parts) : parts_(parts) {}

    bool usable() const {
        MeshDesc_t desc;
        RenderQueue queue({&parts_.executor, 2, true, nullptr});
        QueuedRenderContext context({queue, parts_.executor, parts_.textures, parts_.queries, parts_.toneMapping, parts_.width, parts_.height});
        context.Bind(&parts_.material, nullptr);
        IMesh* mesh = context.GetDynamicMeshEx(kFormat, true, nullptr, nullptr, nullptr);
        mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
        mesh->LockMesh(3, 3, desc);
        const auto at = [&desc](const void* component) { return reinterpret_cast<const uint8_t*>(component) - reinterpret_cast<const uint8_t*>(desc.m_pPosition); };
        const bool packed = desc.m_ActualVertexSize == kKeptMeshStride && at(desc.m_pColor) == offsetof(KeptVertex, colour) &&
                            at(desc.m_pTexCoord[0]) == offsetof(KeptVertex, texture);
        mesh->UnlockMesh(0, 0, desc);
        context.finish();
        return packed;
    }

    // The picture of a few frames of kBatches batches; `taken` counts the blocks the mesh kept.
    std::vector<std::vector<uint8_t>> run(bool keep, Twist twist, int& taken) const {
        taken = 0;
        parts_.context.setRenderTarget(0, 0);
        parts_.context.setViewport({0, 0, parts_.width, parts_.height});
        RenderQueue queue({&parts_.executor, 2, true, nullptr});
        QueuedRenderContext context({queue, parts_.executor, parts_.textures, parts_.queries, parts_.toneMapping, parts_.width, parts_.height});
        const KeptVerticesApi& api = KeptVerticesOfMeshes();
        std::vector<std::vector<uint8_t>> frames;
        for (int frame = 0; frame < 3; ++frame) {
            context.ClearColor4ub(40, 80, 120, 255);
            context.ClearBuffers(true, true, false);
            context.Viewport(0, 0, parts_.width, parts_.height);
            context.MatrixMode(MATERIAL_PROJECTION);
            context.LoadIdentity();
            context.MatrixMode(MATERIAL_VIEW);
            context.LoadIdentity();
            context.MatrixMode(MATERIAL_MODEL);
            context.LoadIdentity();
            context.Bind(&parts_.material, nullptr);
            for (int batch = 0; batch < kBatches; ++batch) drawBatch(context, api, keep, twist, frame * kBatches + batch, taken);
            context.endFrame();
            context.finish();
            frames.emplace_back(static_cast<size_t>(parts_.width) * static_cast<size_t>(parts_.height) * 4);
            parts_.context.readPixels(0, 0, parts_.width, parts_.height, frames.back().data());
        }
        return frames;
    }

    // The render thread stands still while the game thread draws two frames, gives up the first one's decals, builds others in their
    // place and frees those too. The picture has both frames in it. `released`: whether nothing but the test held a block at the end.
    std::vector<uint8_t> runBehind(bool keep, int& taken, bool& released) const {
        taken = 0;
        parts_.context.setRenderTarget(0, 0);
        parts_.context.setViewport({0, 0, parts_.width, parts_.height});
        const KeptVerticesApi& api = KeptVerticesOfMeshes();
        std::vector<uint8_t> picture(static_cast<size_t>(parts_.width) * static_cast<size_t>(parts_.height) * 4);
        const KeptVertex corner = {};
        KeptVertices* last = nullptr;
        std::atomic<bool> open{false};
        {
            RenderQueue queue({&parts_.executor, 2, true, nullptr});
            QueuedRenderContext context({queue, parts_.executor, parts_.textures, parts_.queries, parts_.toneMapping, parts_.width, parts_.height});
            struct Gate { std::atomic<bool>* open; };
            *queue.recording().append<Gate>([](void*, const void* payload) {
                while (!static_cast<const Gate*>(payload)->open->load(std::memory_order_acquire)) std::this_thread::yield();
            }) = {&open};
            context.ClearColor4ub(40, 80, 120, 255);
            context.ClearBuffers(true, true, false);
            context.Viewport(0, 0, parts_.width, parts_.height);
            for (const MaterialMatrixMode_t mode : {MATERIAL_PROJECTION, MATERIAL_VIEW, MATERIAL_MODEL}) {
                context.MatrixMode(mode);
                context.LoadIdentity();
            }
            context.Bind(&parts_.material, nullptr);
            for (int frame = 0; frame < 2; ++frame) {
                for (int batch = 0; batch < kBatches; ++batch) drawBatch(context, api, keep, Twist::None, frame * kBatches + batch, taken);
                // The decals just drawn are gone for their owner; what is built now would take the memory of any block freed too early.
                std::vector<KeptVertices*> others;
                const std::vector<KeptVertex> wrong(kQuads * 4, KeptVertex{{-1.0f + frame, -1.0f, 0.1f}, 0xFFFFFFFFu, {0.5f, 0.5f}});
                for (int i = 0; i < 2000; ++i) others.push_back(api.make(wrong.data(), static_cast<int>(wrong.size())));
                for (KeptVertices* block : others) api.release(block);
                if (frame == 0) context.endFrame();
            }
            if (keep) last = lastBlock(context, api, corner);
            open.store(true, std::memory_order_release);
            context.endFrame();
            context.finish();
            parts_.context.readPixels(0, 0, parts_.width, parts_.height, picture.data());
        }
        released = !last || last->users == 1;
        if (last) api.release(last);
        return picture;
    }

    // Milliseconds a frame: the game thread filling and drawing the batches, the render thread executing them.
    struct Cost { double game = 0, render = 0; };
    // A frame of 200 decals of 330 vertices, drawn from blocks made once. The caches are emptied before the game thread's part and
    // before the render thread's, as the rest of a frame would.
    Cost cost(bool keep) const {
        constexpr int kDecalsAFrame = 200, kVertices = 330, kDecalsABatch = 90, kFrames = 60;
        const KeptVerticesApi& api = KeptVerticesOfMeshes();
        RenderQueue queue({&parts_.executor, 2, true, nullptr});
        QueuedRenderContext context({queue, parts_.executor, parts_.textures, parts_.queries, parts_.toneMapping, parts_.width, parts_.height});
        std::vector<KeptVertices*> blocks;
        for (int d = 0; d < kDecalsAFrame; ++d) {
            std::vector<KeptVertex> vertices;
            while (vertices.size() < kVertices) for (const KeptVertex& vertex : decal(d)) vertices.push_back(vertex);
            blocks.push_back(api.make(vertices.data(), kVertices));
        }
        static std::vector<uint64_t> other(size_t(64) << 17);   // 64 MB
        const auto emptyCaches = [](void*, const void*) { for (size_t i = 0; i < other.size(); i += 8) ++other[i]; };
        struct Nothing { int unused; };
        const auto now = std::chrono::steady_clock::now;
        std::vector<double> game, render;
        double filled = 0;
        for (int frame = 0; frame < kFrames; ++frame) {
            context.Bind(&parts_.material, nullptr);
            context.finish();
            emptyCaches(nullptr, nullptr);
            const auto begin = now();
            // Time stamps in the queue: what lies between them is the batches.
            static std::chrono::steady_clock::time_point first, end;
            for (int d = 0; d < kDecalsAFrame;) {
                const int decals = (std::min)(kDecalsABatch, kDecalsAFrame - d);
                IMesh* mesh = context.GetDynamicMeshEx(kFormat, true, nullptr, nullptr, nullptr);
                mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
                MeshDesc_t desc;
                mesh->LockMesh(decals * kVertices, 3, desc);
                for (int i = 0; i < decals; ++i, ++d) {
                    uint8_t* at = reinterpret_cast<uint8_t*>(desc.m_pPosition) + size_t(i) * kVertices * kKeptMeshStride;
                    if (!keep || !api.take(blocks[size_t(d)], at)) WriteKeptVertices(at, blocks[size_t(d)]->vertices, kVertices);
                }
                for (int i = 0; i < 3; ++i) desc.m_pIndices[i] = static_cast<unsigned short>(desc.m_nFirstVertex + i);
                mesh->UnlockMesh(decals * kVertices, 3, desc);
                if (d == decals) {
                    queue.recording().append<Nothing>(emptyCaches)->unused = 0;
                    queue.recording().append<Nothing>([](void*, const void*) { first = std::chrono::steady_clock::now(); })->unused = 0;
                }
                mesh->Draw();
            }
            filled = std::chrono::duration<double, std::milli>(now() - begin).count();
            queue.recording().append<Nothing>([](void*, const void*) { end = std::chrono::steady_clock::now(); })->unused = 0;
            context.endFrame();
            context.finish();
            game.push_back(filled);
            render.push_back(std::chrono::duration<double, std::milli>(end - first).count());
        }
        context.finish();
        for (KeptVertices* block : blocks) api.release(block);
        const auto middle = [](std::vector<double>& times) { std::sort(times.begin(), times.end()); return times[times.size() / 2]; };
        return {middle(game), middle(render)};
    }

private:
    // A batch of one block of three equal vertices, which covers nothing; the block comes back with the caller as one of its users.
    static KeptVertices* lastBlock(QueuedRenderContext& context, const KeptVerticesApi& api, const KeptVertex& corner) {
        const KeptVertex vertices[3] = {corner, corner, corner};
        KeptVertices* block = api.make(vertices, 3);
        IMesh* mesh = context.GetDynamicMeshEx(kFormat, true, nullptr, nullptr, nullptr);
        mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
        MeshDesc_t desc;
        mesh->LockMesh(3, 3, desc);
        if (!api.take(block, desc.m_pPosition)) WriteKeptVertices(desc.m_pPosition, vertices, 3);
        for (int i = 0; i < 3; ++i) desc.m_pIndices[i] = static_cast<unsigned short>(desc.m_nFirstVertex + i);
        mesh->UnlockMesh(3, 3, desc);
        mesh->Draw();
        return block;
    }

    // The shadow decals' vertex.
    static inline const VertexFormat_t kFormat = VERTEX_POSITION | VERTEX_COLOR | VERTEX_TEXCOORD_SIZE(0, 2);
    static constexpr int kBatches = 4, kDecals = 6, kQuads = 40;    // quads of a decal

    // Quads strewn over the screen, in clip space.
    static std::vector<KeptVertex> decal(int seed) {
        std::vector<KeptVertex> out;
        uint32_t state = static_cast<uint32_t>(seed) * 2654435761u + 1;
        const auto next = [&state] { state = state * 1664525u + 1013904223u; return static_cast<float>(state >> 16) / 65536.0f; };
        for (int quad = 0; quad < kQuads; ++quad) {
            const float x = next() * 1.8f - 1.0f, y = next() * 1.8f - 1.0f, size = 0.02f + 0.1f * next();
            const uint32_t colour = 0xFF000000u | static_cast<uint32_t>(next() * 16777215.0f);
            for (const auto& [u, v] : {std::pair{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}}) out.push_back({{x + u * size, y + v * size, 0.5f}, colour, {u, v}});
        }
        return out;
    }

    void drawBatch(QueuedRenderContext& context, const KeptVerticesApi& api, bool keep, Twist twist, int batch, int& taken) const {
        IMesh* mesh = context.GetDynamicMeshEx(kFormat, true, nullptr, nullptr, nullptr);
        mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
        if (twist == Twist::GivenUp) fill(mesh, api, keep, batch + 1000, 0, taken);
        if (twist == Twist::TwoLocks) {
            fill(mesh, api, keep, batch, kDecals / 2, taken);
            fill(mesh, api, keep, batch + 100, kDecals / 2, taken);
        } else {
            fill(mesh, api, keep, batch, kDecals, taken);
        }
        if (twist == Twist::Rewritten) {     // the third decal's first quad moves
            MeshDesc_t desc;
            const int vertex = 2 * kQuads * 4;
            mesh->ModifyBeginEx(false, vertex, 4, 0, 0, desc);
            for (int i = 0; i < 4; ++i) reinterpret_cast<KeptVertex*>(reinterpret_cast<uint8_t*>(desc.m_pPosition) + i * desc.m_VertexSize_Position)->position[0] = i == 0 || i == 3 ? -0.9f : 0.9f;
            mesh->ModifyEnd(desc);
        }
        if (twist == Twist::Range) mesh->Draw(kQuads * 6, kQuads * 6 * 3);
        else mesh->Draw();
        if (twist == Twist::DrawnTwice) {
            context.MatrixMode(MATERIAL_MODEL);
            context.Translate(0.3f, 0.1f, 0.0f);
            mesh->Draw();
            context.LoadIdentity();
        }
    }

    // Locks room for `decals` decals and writes them: every second one kept, when `keep`. With 0 decals: a full lock, left unfinished.
    void fill(IMesh* mesh, const KeptVerticesApi& api, bool keep, int seed, int decals, int& taken) const {
        MeshDesc_t desc;
        const int room = decals ? decals : kDecals;
        mesh->LockMesh(room * kQuads * 4, room * kQuads * 6, desc);
        int vertex = 0, index = 0;
        for (int d = 0; d < room; ++d) {
            const std::vector<KeptVertex> vertices = decal(seed * 16 + d);
            const int count = static_cast<int>(vertices.size());
            uint8_t* at = reinterpret_cast<uint8_t*>(desc.m_pPosition) + vertex * kKeptMeshStride;
            KeptVertices* block = keep && d % 2 == 0 ? api.make(vertices.data(), count) : nullptr;
            if (block) {
                std::memset(at, 0x7F, static_cast<size_t>(count) * kKeptMeshStride);    // what a batch nobody wrote may hold
                if (api.take(block, at)) ++taken;
                else WriteKeptVertices(at, vertices.data(), count);
                api.release(block);     // at once: the batch and the recorded draws hold it on their own
            } else {
                WriteKeptVertices(at, vertices.data(), count);
            }
            for (int quad = 0; quad < kQuads; ++quad)
                for (const int corner : {0, 2, 1, 0, 3, 2}) desc.m_pIndices[index++] = static_cast<unsigned short>(desc.m_nFirstVertex + vertex + quad * 4 + corner);
            vertex += count;
        }
        if (decals) mesh->UnlockMesh(vertex, index, desc);
        else mesh->UnlockMesh(0, 0, desc);
    }

    Parts parts_;
};

}   // namespace keptverticestest
