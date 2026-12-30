// What the shader binding asks of the other parts of the material system. Phase 3 (textures) implements
// TextureServices; a test supplies stand-ins. MaterialShaderRuntime is what a Material calls to prepare for and
// perform a draw, implemented by ShaderSystem.
#pragma once
#include <cstdint>

#include "gmod/ishader.h"

namespace g64ms {

class Material;

// Textures by name and the mapping of a texture to its shader API handle.
class TextureServices {
public:
    virtual ~TextureServices() = default;
    // The texture for a material var's name; never null (a missing file gives the error texture). load and loadCubeMap may be called
    // from any thread (material load jobs make them while the shader initialises); the other calls come from the thread that draws or records.
    virtual ITexture* load(const char* name, const char* textureGroup, int creationFlags) = 0;
    virtual ITexture* loadCubeMap(const char* name, int creationFlags) = 0;
    // As load, without a reference for the caller, as stock's FindTexture hands a texture out (0x1BE00): whoever keeps it takes
    // its own, and one nobody took stays loaded until the unused textures are removed. Game thread.
    virtual ITexture* find(const char* name, const char* textureGroup, int creationFlags) { return load(name, textureGroup, creationFlags); }
    // As these, for a texture that may turn out not to be wanted: only its file is read.
    virtual ITexture* readAhead(const char* name, const char* textureGroup, bool cubemap) { return cubemap ? loadCubeMap(name, 0) : load(name, textureGroup, 0); }
    // Blocks until the texture's header (size, format, flags) is read; false for a missing or broken file. Any thread.
    virtual bool awaitHeader(ITexture* texture) = 0;
    // The shader API handle of one frame and channel of a texture; 0 when it has none.
    virtual ShaderApiTextureHandle apiHandle(ITexture* texture, int frame, int channel) = 0;
    // What apiHandle tells the streaming without making a handle: the texture is bound in this frame. For a draw whose shader binds a
    // handle it took in an earlier frame, kept in its per-material cache (a command buffer built once).
    virtual void markBound(ITexture* texture) = 0;
    // Makes the handles of a texture before the draws that bind it: a parallel run only reads them (draw_run.h). askBinding, on the
    // recording thread, tells whether makeBindings should be called for it on the drawing thread; it is true once per texture.
    virtual bool askBinding(ITexture*) { return false; }
    virtual void makeBindings(ITexture*) {}
    // The size in texels of the texture's storage (a render target's size after the picmip and size mode).
    virtual void actualSize(ITexture* texture, int& width, int& height) = 0;
    // A reference on a texture, taken and given back by the thread that depends on it (the game thread for a recorded draw,
    // a material load job while it initialises the shader). release also gives back a reference load or loadCubeMap took.
    virtual void retain(ITexture* texture) = 0;
    virtual void release(ITexture* texture) = 0;
    // The handle of a render target's own depth buffer, for the draws that target it; 0 for a texture without one.
    virtual ShaderApiTextureHandle apiDepthHandle(ITexture* texture) = 0;
};

class MaterialShaderRuntime {
public:
    virtual ~MaterialShaderRuntime() = default;
    // InitShaderParams, InitShaderInstance and the snapshots of modulation group 0. Called after the vars are built.
    virtual void initialiseMaterial(Material& material) = 0;
    // The snapshots alone, from the variables as they are now. Draws recorded before keep the state they replace.
    virtual void recomputeState(Material&) {}
    // Game thread. Has every recorded draw executed, and what the frames held for them given back.
    virtual void finishDraws() {}
    // Game thread. A material gives up a shader state that recorded draws still hold.
    virtual void stateReplaced() {}
    // From the destructor of a material: nothing may draw with it any more, although it was bound last.
    virtual void materialGone(const Material&) {}
    // IMaterialInternal::DrawMesh: runs the passes of the bound material against the mesh the shader API is drawing.
    virtual void drawMesh(Material& material, int vertexCompression) = 0;
};

}   // namespace g64ms
