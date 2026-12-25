#include "immediate_context.h"

#include <algorithm>
#include <vector>

#include "shaderapi/ishaderapi.h"
#include "shaderapi/IShaderDevice.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imesh.h"

namespace g64ms {

ImmediateContext::ImmediateContext(IShaderAPI& api, IShaderDevice& device) : api_(api), device_(device) {}

namespace {

constexpr int kQuadVertices = 4;
constexpr int kBoneIndices = 4;   // a vertex's bone matrix indices
constexpr int kQuadIndices = 6;
constexpr unsigned short kQuadTriangles[kQuadIndices] = {0, 2, 1, 1, 2, 3};

// sa12 reads the bound material through GMod's vtable, which Material implements.
::IMaterial* asApiMaterial(Material& material) {
    return reinterpret_cast<::IMaterial*>(static_cast<g64ms::IMaterial*>(&material));
}

template <class T>
T* vertexElement(T* stream, int stride, int vertex) {
    return reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(stream) + static_cast<size_t>(stride) * vertex);
}

// One vertex of the quad: corner 0..3 is (x, y), (x + w, y), (x, y + h), (x + w, y + h).
void writeQuadVertex(MeshDesc_t& desc, VertexFormat_t format, int corner, float x, float y, float w, float h) {
    const float u = static_cast<float>(corner & 1);
    const float v = static_cast<float>(corner >> 1);
    float* position = vertexElement(desc.m_pPosition, desc.m_VertexSize_Position, corner);
    position[0] = x + u * w;
    position[1] = y + v * h;
    position[2] = 0.0f;
    if (desc.m_pNormal) {
        float* normal = vertexElement(desc.m_pNormal, desc.m_VertexSize_Normal, corner);
        normal[0] = 0.0f; normal[1] = 0.0f; normal[2] = 1.0f;
    }
    if (desc.m_pColor) memset(vertexElement(desc.m_pColor, desc.m_VertexSize_Color, corner), 255, 4);
    if (desc.m_pSpecular) memset(vertexElement(desc.m_pSpecular, desc.m_VertexSize_Specular, corner), 255, 4);
    for (int set = 0; set < VERTEX_MAX_TEXTURE_COORDINATES; ++set) {
        if (!desc.m_pTexCoord[set]) continue;
        float* coord = vertexElement(desc.m_pTexCoord[set], desc.m_VertexSize_TexCoord[set], corner);
        const int dimensions = TexCoordSize(set, format);
        for (int d = 0; d < dimensions; ++d) coord[d] = d == 0 ? u : d == 1 ? v : 0.0f;
    }
    if (desc.m_pTangentS) {
        float* tangent = vertexElement(desc.m_pTangentS, desc.m_VertexSize_TangentS, corner);
        tangent[0] = 1.0f; tangent[1] = 0.0f; tangent[2] = 0.0f;
    }
    if (desc.m_pTangentT) {
        float* tangent = vertexElement(desc.m_pTangentT, desc.m_VertexSize_TangentT, corner);
        tangent[0] = 0.0f; tangent[1] = 1.0f; tangent[2] = 0.0f;
    }
}

// The quad of drawClipSpaceQuad: the same corner order as the pixel-space quad.
void writeClipVertex(MeshDesc_t& desc, int corner, const uint8_t colour[4]) {
    float* position = vertexElement(desc.m_pPosition, desc.m_VertexSize_Position, corner);
    position[0] = (corner & 1) ? 1.0f : -1.0f;
    position[1] = (corner >> 1) ? 1.0f : -1.0f;
    position[2] = 1.0f;
    if (desc.m_pColor) {   // D3DCOLOR order: blue, green, red, alpha
        uint8_t* packed = vertexElement(desc.m_pColor, desc.m_VertexSize_Color, corner);
        packed[0] = colour[2]; packed[1] = colour[1]; packed[2] = colour[0]; packed[3] = colour[3];
    }
}

struct ScreenVertex {
    float x, y, z;
    float u, v;
};

// Screen space quads carry the tangent frame of a flat surface facing the camera, as the stock ones do.
void writeScreenVertex(MeshDesc_t& desc, VertexFormat_t format, int index, const ScreenVertex& vertex) {
    float* position = vertexElement(desc.m_pPosition, desc.m_VertexSize_Position, index);
    position[0] = vertex.x;
    position[1] = vertex.y;
    position[2] = vertex.z;
    if (desc.m_pNormal) {
        float* normal = vertexElement(desc.m_pNormal, desc.m_VertexSize_Normal, index);
        normal[0] = 0.0f; normal[1] = 0.0f; normal[2] = 1.0f;
    }
    if (desc.m_pTangentS) {
        float* tangent = vertexElement(desc.m_pTangentS, desc.m_VertexSize_TangentS, index);
        tangent[0] = 0.0f; tangent[1] = 1.0f; tangent[2] = 0.0f;
    }
    if (desc.m_pTangentT) {
        float* tangent = vertexElement(desc.m_pTangentT, desc.m_VertexSize_TangentT, index);
        tangent[0] = 1.0f; tangent[1] = 0.0f; tangent[2] = 0.0f;
    }
    if (desc.m_pColor) memset(vertexElement(desc.m_pColor, desc.m_VertexSize_Color, index), 255, 4);
    for (int set = 0; set < VERTEX_MAX_TEXTURE_COORDINATES; ++set) {
        if (!desc.m_pTexCoord[set]) continue;
        float* coord = vertexElement(desc.m_pTexCoord[set], desc.m_VertexSize_TexCoord[set], index);
        const int dimensions = TexCoordSize(set, format);
        for (int d = 0; d < dimensions; ++d) coord[d] = d == 0 ? vertex.u : d == 1 ? vertex.v : 0.0f;
    }
}

constexpr int kQuadCorners = 4;

// Draws the quads (four vertices each, corners in a loop) as two triangles apiece.
void drawScreenQuads(IMesh& mesh, VertexFormat_t format, const std::vector<ScreenVertex>& vertices) {
    const int vertexCount = static_cast<int>(vertices.size());
    const int quadCount = vertexCount / kQuadCorners;
    const int indexCount = quadCount * kQuadIndices;
    mesh.SetPrimitiveType(MATERIAL_TRIANGLES);
    MeshDesc_t desc;
    mesh.LockMesh(vertexCount, indexCount, desc);
    for (int i = 0; i < vertexCount; ++i) writeScreenVertex(desc, format, i, vertices[static_cast<size_t>(i)]);
    for (int quad = 0; quad < quadCount; ++quad) {
        const unsigned short first = static_cast<unsigned short>(desc.m_nFirstVertex + quad * kQuadCorners);
        unsigned short* indices = desc.m_pIndices + quad * kQuadIndices;
        const unsigned short triangles[kQuadIndices] = {0, 1, 2, 0, 2, 3};
        for (int i = 0; i < kQuadIndices; ++i) indices[i] = static_cast<unsigned short>(first + triangles[i]);
    }
    mesh.UnlockMesh(vertexCount, indexCount, desc);
    mesh.Draw();
}

}   // namespace

void ImmediateContext::drawScreenSpaceQuad(int targetWidth, int targetHeight) {
    if (!current_ || targetWidth <= 0 || targetHeight <= 0) return;
    const VertexFormat_t format = current_->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
    if (format == 0) return;
    // Texel centres sit half a texel inside the edge, as in D3D9 pixel space.
    const float left = 0.5f / static_cast<float>(targetWidth);
    const float right = (static_cast<float>(targetWidth) - 0.5f) / static_cast<float>(targetWidth);
    const float top = 0.5f / static_cast<float>(targetHeight);
    const float bottom = (static_cast<float>(targetHeight) - 0.5f) / static_cast<float>(targetHeight);
    drawScreenQuads(*dynamicMesh(), format,
                    {{-1.0f, -1.0f, 0.0f, left, bottom}, {-1.0f, 1.0f, 0.0f, left, top}, {1.0f, 1.0f, 0.0f, right, top}, {1.0f, -1.0f, 0.0f, right, bottom}});
    ++drawCalls_;
}

void ImmediateContext::drawScreenSpaceRectangle(const ScreenRect& rect, int viewportWidth, int viewportHeight) {
    if (!current_ || rect.width <= 0 || rect.height <= 0 || rect.sourceWidth <= 0 || rect.sourceHeight <= 0 || viewportWidth <= 0 || viewportHeight <= 0) return;
    const VertexFormat_t format = current_->GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
    if (format == 0) return;
    const int xDice = (std::max)(rect.xDice, 1);
    const int yDice = (std::max)(rect.yDice, 1);
    const float vpWidth = static_cast<float>(viewportWidth);
    const float vpHeight = static_cast<float>(viewportHeight);

    // Pixel corners to clip space, with the half pixel offset of D3D9.
    const float left = (2.0f * static_cast<float>(rect.x) - 1.0f) / vpWidth - 1.0f;
    const float right = (2.0f * static_cast<float>(rect.x + rect.width) - 1.0f) / vpWidth - 1.0f;
    const float top = 1.0f - (2.0f * static_cast<float>(rect.y) - 1.0f) / vpHeight;
    const float bottom = 1.0f - (2.0f * static_cast<float>(rect.y + rect.height) - 1.0f) / vpHeight;

    // Source texel centres: the rectangle's edge pixels map to the first and last source texels.
    const float stepU = rect.width < 2 ? 0.0f : (rect.u1 - rect.u0) / static_cast<float>(rect.width - 1);
    const float stepV = rect.height < 2 ? 0.0f : (rect.v1 - rect.v0) / static_cast<float>(rect.height - 1);
    const float invSourceWidth = 1.0f / static_cast<float>(rect.sourceWidth);
    const float invSourceHeight = 1.0f / static_cast<float>(rect.sourceHeight);
    const float u0 = (rect.u0 + 0.5f - stepU * 0.5f) * invSourceWidth;
    const float v0 = (rect.v0 + 0.5f - stepV * 0.5f) * invSourceHeight;
    const float u1 = (rect.u1 + 0.5f + stepU * 0.5f) * invSourceWidth;
    const float v1 = (rect.v1 + 0.5f + stepV * 0.5f) * invSourceHeight;

    std::vector<ScreenVertex> vertices;
    vertices.reserve(static_cast<size_t>(xDice) * static_cast<size_t>(yDice) * kQuadCorners);
    const float cellX = (right - left) / static_cast<float>(xDice);
    const float cellY = (top - bottom) / static_cast<float>(yDice);
    const float cellU = (u1 - u0) / static_cast<float>(xDice);
    const float cellV = (v1 - v0) / static_cast<float>(yDice);
    for (int i = 0; i < xDice; ++i) {
        for (int j = 0; j < yDice; ++j) {
            const float xa = left + static_cast<float>(i) * cellX, xb = left + static_cast<float>(i + 1) * cellX;
            const float ya = top - static_cast<float>(j) * cellY, yb = top - static_cast<float>(j + 1) * cellY;
            const float ua = u0 + static_cast<float>(i) * cellU, ub = u0 + static_cast<float>(i + 1) * cellU;
            const float va = v0 + static_cast<float>(j) * cellV, vb = v0 + static_cast<float>(j + 1) * cellV;
            vertices.insert(vertices.end(), {{xa, ya, 0.0f, ua, va}, {xb, ya, 0.0f, ub, va}, {xb, yb, 0.0f, ub, vb}, {xa, yb, 0.0f, ua, vb}});
        }
    }
    drawScreenQuads(*dynamicMesh(), format, vertices);
    ++drawCalls_;
}

void ImmediateContext::setRenderTarget(intptr_t colorHandle, intptr_t depthHandle) {
    api_.SetRenderTarget(colorHandle ? colorHandle : SHADER_RENDERTARGET_BACKBUFFER,
                         depthHandle ? depthHandle : SHADER_RENDERTARGET_DEPTHBUFFER);
}

void ImmediateContext::setViewport(const Viewport& viewport) {
    ShaderViewport_t shaderViewport;
    shaderViewport.Init(viewport.x, viewport.y, viewport.width, viewport.height);
    api_.SetViewports(1, &shaderViewport);
}

void ImmediateContext::setPixelSpaceMatrices(int width, int height) {
    api_.MatrixMode(MATERIAL_PROJECTION);
    api_.LoadIdentity();
    api_.Ortho(0, 0, width, height, -1, 1);
    api_.MatrixMode(MATERIAL_VIEW);
    api_.LoadIdentity();
    api_.MatrixMode(MATERIAL_MODEL);
    api_.LoadIdentity();
}

void ImmediateContext::clear(uint8_t r, uint8_t g, uint8_t b, uint8_t a, bool clearDepth, int width, int height) {
    api_.ClearColor4ub(r, g, b, a);
    api_.ClearBuffers(true, clearDepth, clearDepth, width, height);
}

void ImmediateContext::bind(Material& material, Material* bound) {
    material.Precache();
    // Every pixel shader multiplies its output by the tone mapping scale (constant c30), and the shader API resets its
    // constants to zero when it resets its render state: without this call every draw is black. 1 is the scale without HDR.
    api_.SetToneMappingScaleLinear(toneMappingScale_);
    current_ = &material;
    bound_ = bound ? bound : &material;
    api_.Bind(asApiMaterial(material));
}

IMesh* ImmediateContext::dynamicMesh(bool buffered, IMesh* vertexOverride, IMesh* indexOverride, int boneWeights) {
    ++dynamicFetches_;
    return current_ ? api_.GetDynamicMesh(asApiMaterial(*current_), boneWeights, buffered, vertexOverride, indexOverride) : nullptr;
}

IMesh* ImmediateContext::dynamicMeshWithFormat(VertexFormat_t format, bool buffered, IMesh* vertexOverride, IMesh* indexOverride, int boneWeights) {
    ++dynamicFetches_;
    return current_ ? api_.GetDynamicMeshEx(asApiMaterial(*current_), format, boneWeights, buffered, vertexOverride, indexOverride) : nullptr;
}

IMesh* ImmediateContext::createStaticMesh(VertexFormat_t format, const char* textureGroup) {
    return device_.CreateStaticMesh(format, textureGroup, current_ ? asApiMaterial(*current_) : nullptr);
}

void ImmediateContext::destroyStaticMesh(IMesh* mesh) { device_.DestroyStaticMesh(mesh); }

void ImmediateContext::drawQuad(Material& material, float x, float y, float width, float height) {
    bind(material);
    const VertexFormat_t format = material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED;
    if (format == 0) return;   // the shader took no snapshot: nothing to draw
    drawQuadInMesh(*dynamicMesh(), format, x, y, width, height);
    ++drawCalls_;
}

void fillQuadMesh(IMesh& mesh, VertexFormat_t format, float x, float y, float width, float height) {
    mesh.SetPrimitiveType(MATERIAL_TRIANGLES);
    MeshDesc_t desc;
    mesh.LockMesh(kQuadVertices, kQuadIndices, desc);
    if (desc.m_pBoneWeight) for (int corner = 0; corner < kQuadVertices; ++corner) memset(vertexElement(desc.m_pBoneWeight, desc.m_VertexSize_BoneWeight, corner), 0, sizeof(float) * desc.m_NumBoneWeights);
    if (desc.m_pBoneMatrixIndex) for (int corner = 0; corner < kQuadVertices; ++corner) memset(vertexElement(desc.m_pBoneMatrixIndex, desc.m_VertexSize_BoneMatrixIndex, corner), 0, sizeof *desc.m_pBoneMatrixIndex * kBoneIndices);
    for (int corner = 0; corner < kQuadVertices; ++corner) writeQuadVertex(desc, format, corner, x, y, width, height);
    for (int i = 0; i < kQuadIndices; ++i) desc.m_pIndices[i] = static_cast<unsigned short>(desc.m_nFirstVertex + kQuadTriangles[i]);
    mesh.UnlockMesh(kQuadVertices, kQuadIndices, desc);
}

void drawQuadInMesh(IMesh& mesh, VertexFormat_t format, float x, float y, float width, float height) {
    fillQuadMesh(mesh, format, x, y, width, height);
    mesh.Draw();
}

void ImmediateContext::drawClipSpaceQuad(Material& material, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    bind(material);
    if ((material.GetVertexFormat() & ~VERTEX_FORMAT_COMPRESSED) == 0) return;
    IMesh* mesh = dynamicMesh();
    mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
    MeshDesc_t desc;
    mesh->LockMesh(kQuadVertices, kQuadIndices, desc);
    const uint8_t colour[4] = {r, g, b, a};
    for (int corner = 0; corner < kQuadVertices; ++corner) writeClipVertex(desc, corner, colour);
    for (int i = 0; i < kQuadIndices; ++i) desc.m_pIndices[i] = static_cast<unsigned short>(desc.m_nFirstVertex + kQuadTriangles[i]);
    mesh->UnlockMesh(kQuadVertices, kQuadIndices, desc);
    mesh->Draw();
    ++drawCalls_;
}

void ImmediateContext::readPixels(int x, int y, int width, int height, uint8_t* rgba) {
    api_.ReadPixels(x, y, width, height, rgba, IMAGE_FORMAT_RGBA8888);
}

}   // namespace g64ms
