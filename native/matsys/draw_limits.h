// How much one draw may hold: the answers of IMatRenderContext::GetMaxVerticesToRender and GetMaxIndicesToRender.
#pragma once

#include <algorithm>

#include "materialsystem/imesh.h"

#include "gmod/imaterial.h"
#include "sa12/vertexdesc.h"

namespace g64ms {

// The most one draw may hold: what the context answers at most (our dynamic meshes hold up to min(buffer / vertex size, 65535)).
constexpr int kMaxDrawVertices = 32768;
constexpr int kMaxDrawIndices = 32768;

// The vertices a material can draw at once, as the shader API answers it (stock: the dynamic vertex buffer,
// DYNAMIC_VERTEX_BUFFER_MEMORY, over the size of the material's vertex), at most what our dynamic mesh holds. The engine
// also cuts the world's static meshes at this count: a larger answer gives fewer, larger world meshes than stock.
inline int MaxVerticesToRender(IMaterial* material) {
    // A material without a vertex format (no shader, or not loaded) answers the full count: the client divides by the answer and
    // cuts its batches by it, so 0 would loop or fault.
    if (!material) return kMaxDrawVertices;
    VertexDesc_t desc;
    sa12::ComputeVertexDesc(nullptr, material->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED, desc);
    if (desc.m_ActualVertexSize <= 0) return kMaxDrawVertices;
    return (std::min)(static_cast<int>(DYNAMIC_VERTEX_BUFFER_MEMORY) / desc.m_ActualVertexSize, kMaxDrawVertices);
}

}   // namespace g64ms
