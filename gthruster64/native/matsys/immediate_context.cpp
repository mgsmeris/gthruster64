#include "immediate_context.h"

#include "shaderapi/ishaderapi.h"
#include "shaderapi/IShaderDevice.h"
#include "materialsystem/imaterial.h"
#include "materialsystem/imesh.h"

namespace g64ms {

ImmediateContext::ImmediateContext(IShaderAPI& api, IShaderDevice& device) : api_(api), device_(device) {}

namespace {

constexpr int kQuadVertices = 4;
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

}   // namespace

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

void ImmediateContext::bind(Material& material) {
    material.Precache();
    // Every pixel shader multiplies its output by the tone mapping scale (constant c30), and the shader API resets its
    // constants to zero when it resets its render state: without this call every draw is black. 1 is the scale without HDR.
    api_.SetToneMappingScaleLinear(toneMappingScale_);
    current_ = &material;
    api_.Bind(asApiMaterial(material));
}

IMesh* ImmediateContext::dynamicMesh(bool buffered, IMesh* vertexOverride, IMesh* indexOverride) {
    return current_ ? api_.GetDynamicMesh(asApiMaterial(*current_), 0, buffered, vertexOverride, indexOverride) : nullptr;
}

IMesh* ImmediateContext::dynamicMeshWithFormat(VertexFormat_t format, bool buffered, IMesh* vertexOverride, IMesh* indexOverride) {
    return current_ ? api_.GetDynamicMeshEx(asApiMaterial(*current_), format, 0, buffered, vertexOverride, indexOverride) : nullptr;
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

void drawQuadInMesh(IMesh& mesh, VertexFormat_t format, float x, float y, float width, float height) {
    mesh.SetPrimitiveType(MATERIAL_TRIANGLES);
    MeshDesc_t desc;
    mesh.LockMesh(kQuadVertices, kQuadIndices, desc);
    for (int corner = 0; corner < kQuadVertices; ++corner) writeQuadVertex(desc, format, corner, x, y, width, height);
    for (int i = 0; i < kQuadIndices; ++i) desc.m_pIndices[i] = static_cast<unsigned short>(desc.m_nFirstVertex + kQuadTriangles[i]);
    mesh.UnlockMesh(kQuadVertices, kQuadIndices, desc);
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
