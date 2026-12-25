// Vertices a dynamic mesh's batch refers to instead of holding a copy (docs/skybox-coverage.md, "Displacement shadows").
//
// The game fills a dynamic mesh by writing into its locked memory, and the render thread copies that memory into the graphics
// card's. Code of ours that has the finished vertices lying ready can skip the first copy: the locked mesh notes where they are, and
// the render thread writes them out in their place. The graphics card gets the same bytes either way.
//
// A block never changes once it is made. Its count of users belongs to the game thread: the owner, the batch that refers to it, and
// every frame buffer with a recorded draw of that batch. g64render.dll makes and frees the blocks; the in-game module, which can be
// unloaded while draws are still queued, only holds pointers.
//
// Shared by g64render.dll and the in-game module, so it includes no SDK header.
#pragma once
#include <emmintrin.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace g64ms {

// Position, colour and texture coordinate back to back.
struct KeptVertex {
    float position[3];
    uint32_t colour;
    float texture[2];
};
static_assert(sizeof(KeptVertex) == 24);

// The same vertex in a mesh whose format has these three components: 32 bytes, the last 8 of them zeros.
constexpr int kKeptMeshStride = 32;

struct KeptVertices {
    int users;
    int count;
    const KeptVertex* vertices;
};

// What G64RenderKeptVertices hands out. Game thread only.
struct KeptVerticesApi {
    // A block with a copy of `vertices` and one user, the caller.
    KeptVertices* (*make)(const KeptVertex* vertices, int count);
    void (*release)(KeptVertices* block);
    // The dynamic mesh locked now takes the block's vertices for the bytes at `destination`. False, with nothing changed: no such mesh is
    // locked there, and the caller writes the vertices itself.
    bool (*take)(KeptVertices* block, void* destination);
};
using KeptVerticesFn = const KeptVerticesApi* (*)();
constexpr const char* kKeptVerticesExport = "G64RenderKeptVertices";

// Where a block stands in a batch.
struct KeptSpan {
    int firstVertex;
    KeptVertices* block;
};

inline void WriteKeptVertices(void* out, const KeptVertex* vertices, int count) {
    auto* at = static_cast<uint8_t*>(out);
    for (const KeptVertex *vertex = vertices, *end = vertices + count; vertex != end; ++vertex, at += kKeptMeshStride) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(at), _mm_loadu_si128(reinterpret_cast<const __m128i*>(vertex)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(at + offsetof(KeptVertex, texture)), _mm_loadl_epi64(reinterpret_cast<const __m128i*>(vertex->texture)));
    }
}

// A batch of kKeptMeshStride vertices: `written` with the spans, in ascending order, in place of what it holds there. Those bytes of
// `written` are not read: nobody wrote them.
inline void CopyWithKeptVertices(uint8_t* out, const uint8_t* written, int vertexCount, const KeptSpan* spans, int spanCount) {
    int done = 0;
    const auto copyWritten = [&](int end) {
        if (end > done) std::memcpy(out + size_t(done) * kKeptMeshStride, written + size_t(done) * kKeptMeshStride, size_t(end - done) * kKeptMeshStride);
    };
    for (const KeptSpan *span = spans, *end = spans + spanCount; span != end && span->firstVertex < vertexCount; ++span) {
        copyWritten(span->firstVertex);
        const int left = vertexCount - span->firstVertex;
        const int count = span->block->count < left ? span->block->count : left;
        WriteKeptVertices(out + size_t(span->firstVertex) * kKeptMeshStride, span->block->vertices, count);
        done = span->firstVertex + count;
    }
    copyWritten(vertexCount);
}

}   // namespace g64ms
