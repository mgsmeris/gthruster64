// ImmediateContext: the part of the render context that binds a material and draws a mesh through sa12 on the
// calling thread. It is the executor of phase 4 ("mode 0": no queue); the 236-slot IMatRenderContext of the game is
// built on these calls in the following step (section 4.4 of docs/materialsystem-rewrite.md).
//
// The context speaks sa12's own interfaces (IShaderAPI, IShaderDevice), which sa12 serves in GMod's layout.
#pragma once
#include <cstdint>

#include "mathlib/vector.h"

#include "material.h"

class IShaderAPI;
class IShaderDevice;
class IMesh;

namespace g64ms {

struct Viewport {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

// Fills `mesh` with the quad of ImmediateContext::drawQuad in `format`; `mesh` is a dynamic or a static mesh of any context.
// Elements the quad does not set (bone weights and indices) are zero.
void fillQuadMesh(IMesh& mesh, VertexFormat_t format, float x, float y, float width, float height);
// fillQuadMesh, then the quad drawn.
void drawQuadInMesh(IMesh& mesh, VertexFormat_t format, float x, float y, float width, float height);

class ImmediateContext {
public:
    ImmediateContext(IShaderAPI& api, IShaderDevice& device);

    // Render target (a shader API texture handle; 0 selects the back buffer), viewport, and the matrices of a
    // pixel-space 2D scene: model and view are identity, projection maps (0,0)-(width,height) to the target with y up.
    void setRenderTarget(intptr_t colorHandle, intptr_t depthHandle);
    void setViewport(const Viewport& viewport);
    void setPixelSpaceMatrices(int width, int height);
    // Clears the colour, and depth and stencil, of the bound target; width and height are its size.
    void clear(uint8_t r, uint8_t g, uint8_t b, uint8_t a, bool clearDepth, int width, int height);

    // IMatRenderContext::Bind. The material is precached (shader init and snapshots) when it is not yet.
    // `bound` is the material the game bound when that is not the one drawn with (a sub-rectangle draws with its page).
    void bind(Material& material, Material* bound = nullptr);
    // The material draws and meshes use.
    Material* currentMaterial() const { return current_; }
    // What GetCurrentMaterial answers: the material as the game bound it. Stock's Bind keeps the bound material's
    // GetRealTimeVersion, which a sub-rectangle answers with itself (CMaterialSubRect slot 94, materialsystem 0xEF70).
    Material* boundMaterial() const { return bound_; }

    // The scale every pixel shader multiplies its output by; 1 without HDR. Sent with every bind.
    void setToneMappingScale(const Vector& scale) { toneMappingScale_ = scale; }
    const Vector& toneMappingScale() const { return toneMappingScale_; }
    // A parallel draw run's worker context starts with the render thread's bound material and scale (parallel_draws.h).
    void copyDrawState(const ImmediateContext& from) {
        current_ = from.current_;
        bound_ = from.bound_;
        toneMappingScale_ = from.toneMappingScale_;
    }

    // The dynamic mesh for the bound material (GetDynamicMesh) and static meshes.
    // The dynamic mesh for the bound material, with the caller's own vertex or index buffers when given.
    // `boneWeights`: how many the vertices carry at least, whatever the format (dynamicBoneWeights).
    IMesh* dynamicMesh(bool buffered = true, IMesh* vertexOverride = nullptr, IMesh* indexOverride = nullptr, int boneWeights = 0);
    IMesh* dynamicMeshWithFormat(VertexFormat_t format, bool buffered, IMesh* vertexOverride, IMesh* indexOverride, int boneWeights);
    IMesh* createStaticMesh(VertexFormat_t format, const char* textureGroup);
    void destroyStaticMesh(IMesh* mesh);

    // Binds `material` and draws an axis-aligned quad of two triangles in the current pixel space, filling every
    // vertex stream the material's format has (white colour, normal +z, texture coordinates 0..1, a tangent frame).
    void drawQuad(Material& material, float x, float y, float width, float height);

    // Binds `material` and draws a quad over the whole render target in clip space (x and y from -1 to 1, z at the far
    // plane) with one vertex colour: the draw behind DrawClearBufferQuad.
    void drawClipSpaceQuad(Material& material, uint8_t r, uint8_t g, uint8_t b, uint8_t a);

    // The source and destination of IMatRenderContext::DrawScreenSpaceRectangle, in pixels of the viewport and of the source.
    struct ScreenRect {
        int x, y, width, height;
        float u0, v0, u1, v1;
        int sourceWidth, sourceHeight;
        int xDice, yDice;
    };
    // Both draw with the bound material over the whole render target (the quad) or a rectangle of the viewport, in clip space:
    // the caller has set the view and projection matrices to identity.
    void drawScreenSpaceQuad(int targetWidth, int targetHeight);
    void drawScreenSpaceRectangle(const ScreenRect& rect, int viewportWidth, int viewportHeight);

    // Reads the bound render target back as RGBA8; waits for the GPU.
    void readPixels(int x, int y, int width, int height, uint8_t* rgba);

    uint64_t drawCalls() const { return drawCalls_; }
    // Moves every time the dynamic mesh is handed out: a holder whose count is still current knows nobody locked it since.
    uint64_t dynamicFetches() const { return dynamicFetches_; }

private:
    IShaderAPI& api_;
    IShaderDevice& device_;
    Material* current_ = nullptr;
    Material* bound_ = nullptr;
    Vector toneMappingScale_ = Vector(1.0f, 1.0f, 1.0f);
    uint64_t drawCalls_ = 0;
    uint64_t dynamicFetches_ = 0;
};

}   // namespace g64ms
