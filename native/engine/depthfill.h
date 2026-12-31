// The world's depth before its materials (engine.dll 100990, called by Shader_WorldZFill, FFE60, and by FEF80): the corners of
// every opaque surface in view, without anything but their positions, and the triangles between them. The engine's compiler
// left the general mesh builder in: for each corner it adds a size to eleven write pointers in memory, ten of which nobody
// uses here, and raises two counters.
//
// The same corners and indices in the same order, with the builder's fields read once per group of surfaces and written back at
// its end. A surface's record, its corner list and the corners lie in three different places; the ones a few surfaces ahead
// are fetched while the present one is written.
#pragma once
#include "detour.h"
#include "lightmarks.h"

#include <xmmintrin.h>
#include <algorithm>

namespace depthfill
{
using enginepatch::At;
using enginepatch::FunctionSite;

constexpr FunctionSite AddGroup = { 0x100990, 0xE33, 0xdee8d43ff691304eull };

namespace world   // further than lightmarks::world
{
constexpr size_t Vertices = 0x38, SurfaceData = 0xE0, Corners = 0x108, Primitives = 0x148, PrimitiveIndices = 0x168;
}
namespace surface
{
constexpr size_t FirstCorner = 0x0C;
constexpr uint32_t OnDisplacement = 1u << 11, HasPrimitives = 1u << 15, NotDrawn = 1u << 16;
constexpr int CornerCountShift = 24;   // in the flags
}
constexpr size_t SurfaceDataSize = 0x10, SurfaceDataPrimitive = 0x0E;
namespace primitive { constexpr size_t Size = 0x0C, FirstIndex = 0x04, IndexCount = 0x06, VertexCount = 0x0A; }

// The surfaces of a group lie in blocks of up to 15, each naming the next.
struct SurfaceBlock
{
    int16_t next;
    int16_t count;
    const char* surfaces[15];
};
static_assert(sizeof(SurfaceBlock) == 0x80 && offsetof(SurfaceBlock, surfaces) == 0x08);

// CMeshBuilder, as far as this code uses it.
namespace builder
{
constexpr size_t Indices = 0x118, IndexStep = 0x128, IndexCount = 0x13C, FirstVertex = 0x140, IndexAt = 0x144;
constexpr size_t PositionSize = 0x158, MostVertices = 0x258, VertexCount = 0x25C, Position = 0x260;
// Every write pointer and the size it grows by with each corner.
struct Stream { size_t pointer, size; };
constexpr Stream Streams[] = { { 0x260, 0x158 }, { 0x268, 0x164 }, { 0x2B0, 0x168 }, { 0x270, 0x170 }, { 0x278, 0x174 }, { 0x280, 0x178 },
                               { 0x288, 0x17C }, { 0x290, 0x180 }, { 0x298, 0x184 }, { 0x2A0, 0x188 }, { 0x2A8, 0x18C } };
}

using AddGroupFn = void(SurfaceBlock* const* blocks, const int16_t* firstBlock, char* mesh, int* cornersBefore, uint32_t wantedFlags);

inline char* g_engine;

// Writes corners and indices behind those the builder has; Finish() leaves it as the engine's code would.
class MeshWriter
{
public:
    explicit MeshWriter(char* mesh)
        : mesh_(mesh), position_(At<char*>(mesh, builder::Position)), indices_(At<uint16_t*>(mesh, builder::Indices)), positionSize_(At<int>(mesh, builder::PositionSize)),
          indexAt_(At<int>(mesh, builder::IndexAt)), indexStep_(At<uint8_t>(mesh, builder::IndexStep)), firstVertex_(At<uint16_t>(mesh, builder::FirstVertex))
    {
    }
    void AddCorner(const float* position)
    {
        memcpy(position_, position, 3 * sizeof(float));
        position_ += positionSize_;
        corners_++;
    }
    void AddIndex(uint32_t corner)
    {
        indices_[indexAt_] = static_cast<uint16_t>(corner + firstVertex_);
        indexAt_ += indexStep_;
        indexed_ = true;
    }
    void Finish()
    {
        if (corners_)
        {
            for (const builder::Stream& stream : builder::Streams) At<char*>(mesh_, stream.pointer) += static_cast<ptrdiff_t>(At<int>(mesh_, stream.size)) * corners_;
            const int count = At<int>(mesh_, builder::VertexCount) += corners_;
            int& most = At<int>(mesh_, builder::MostVertices);
            most = (std::max)(most, count);
        }
        if (indexed_) At<int>(mesh_, builder::IndexAt) = At<int>(mesh_, builder::IndexCount) = indexAt_;
    }

private:
    char* const mesh_;
    char* position_;
    uint16_t* const indices_;
    const ptrdiff_t positionSize_;
    int indexAt_;
    const int indexStep_;
    const uint32_t firstVertex_;
    int corners_ = 0;
    bool indexed_ = false;
};

inline void Fetch(const void* at) { _mm_prefetch(static_cast<const char*>(at), _MM_HINT_T0); }

// In place of the engine's function. `cornersBefore`: of the surfaces already in the mesh, raised by those added here.
inline void AddGroupRewritten(SurfaceBlock* const* blocks, const int16_t* firstBlock, char* mesh, int* cornersBefore, uint32_t wantedFlags)
{
    using Position = float[3];
    const char* const map = At<const char*>(g_engine, lightmarks::RvaWorld);
    const Position* const vertices = At<const Position*>(map, world::Vertices);
    const uint16_t* const corners = At<const uint16_t*>(map, world::Corners);
    MeshWriter writer(mesh);
    int before = *cornersBefore;
    for (int at = *firstBlock; at != -1; at = (*blocks)[at].next)
    {
        const SurfaceBlock& block = (*blocks)[at];
        for (int i = 0; i < block.count; i++)
        {
            constexpr int RecordAhead = 6, CornersAhead = 3;
            if (i + RecordAhead < block.count) Fetch(block.surfaces[i + RecordAhead]);
            if (i + CornersAhead < block.count) Fetch(corners + At<int>(block.surfaces[i + CornersAhead], surface::FirstCorner));

            const char* const from = block.surfaces[i];
            const uint32_t flags = At<uint32_t>(from, lightmarks::surface::Flags);
            if (!(flags & wantedFlags) || (flags & surface::NotDrawn)) continue;
            const int cornerCount = static_cast<int>(flags >> surface::CornerCountShift);
            const uint16_t* const corner = corners + At<int>(from, surface::FirstCorner);
            if (flags & surface::HasPrimitives)
            {
                uint32_t index = 0;
                if (!(flags & surface::OnDisplacement))
                {
                    const ptrdiff_t place = (from - At<const char*>(map, lightmarks::world::Surfaces)) / static_cast<ptrdiff_t>(lightmarks::surface::Size);
                    index = At<uint16_t>(At<const char*>(map, world::SurfaceData) + place * static_cast<ptrdiff_t>(SurfaceDataSize), SurfaceDataPrimitive);
                }
                const char* const listed = At<const char*>(map, world::Primitives) + index * primitive::Size;
                if (!At<uint16_t>(listed, primitive::VertexCount))   // else the surface is left out, but its corners are counted
                {
                    for (int c = 0; c < cornerCount; c++) writer.AddCorner(vertices[corner[c]]);
                    const uint16_t* const indices = At<const uint16_t*>(map, world::PrimitiveIndices) + At<uint16_t>(listed, primitive::FirstIndex);
                    for (int n = 0; n < At<uint16_t>(listed, primitive::IndexCount); n++) writer.AddIndex(static_cast<uint32_t>(before) + indices[n]);
                }
            }
            else
            {
                // A fan around the first corner. The engine writes two corners even for a surface that has fewer.
                const int triangles = (std::max)(cornerCount - 2, 0);
                for (int c = 0; c < triangles + 2; c++) writer.AddCorner(vertices[corner[c]]);
                const auto first = static_cast<uint32_t>(before);
                for (uint32_t t = 0; t < static_cast<uint32_t>(triangles); t++)
                {
                    writer.AddIndex(first);
                    writer.AddIndex(first + t + 1);
                    writer.AddIndex(first + t + 2);
                }
            }
            before += cornerCount;
        }
    }
    writer.Finish();
    *cornersBefore = before;
}

inline enginepatch::Replacement g_patch;

// Game thread, between frames.
inline const char* Remove() { return g_patch.Remove(); }

// Game thread, between frames. nullptr when installed, else why not.
inline const char* Install(unsigned char* engine)
{
    g_engine = reinterpret_cast<char*>(engine);
    return g_patch.Install(engine, AddGroup, reinterpret_cast<const void*>(&AddGroupRewritten));
}
}
