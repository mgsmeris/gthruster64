// The texture library wired for the material system: the search paths files are read from, the copy-queue uploader,
// the streaming texture system and the TextureServices over them, all on the device sa12 draws with.
// The library's headers stay out of this one so that code built on the SDK headers can hold a stack.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "render/textures/byte_source.h"
#include "shader_services.h"

namespace g64ms {

// What the game asks for when it makes a render target (IMaterialSystem::CreateNamedRenderTargetTextureEx and its relatives);
// the numbers are the game's RenderTargetSizeMode_t, ImageFormat and MaterialRenderTargetDepth_t.
struct RenderTargetRequest {
    int width = 0;
    int height = 0;
    int sizeMode = 1;
    int format = 0;
    int depthMode = 0;
    uint32_t textureFlags = 0;
    uint32_t renderTargetFlags = 0;
};

class TextureNames;

class TextureStack {
public:
    // `searchPaths` are directories and "*_dir.vpk" packs in lookup order. Null when the texture system cannot start.
    static std::unique_ptr<TextureStack> create(const std::vector<std::string>& searchPaths);
    // Reads files through `files`, which must outlive the stack (the game's file system), and so must `names`.
    static std::unique_ptr<TextureStack> create(const g64tex::FileOpener& files, TextureNames* names);
    ~TextureStack();
    TextureStack(const TextureStack&) = delete;
    TextureStack& operator=(const TextureStack&) = delete;

    TextureServices& services();

    // ---- the texture slots of IMaterialSystem. Each result carries one reference for the caller.
    // True when a texture of this name, or of the one it is an alias of, was loaded or created.
    bool isLoaded(const char* name) const;
    // StreamingTextureServices::realName.
    std::string realName(const char* name) const;
    // Starts loading a file texture nobody holds yet (any thread). The texture stays loaded for the game's own lookup.
    void prefetch(const char* name, const char* group);
    ITexture* createProcedural(const char* name, const char* group, int width, int height, int format, uint32_t flags);
    ITexture* createFromBits(const char* name, const char* group, int width, int height, int mips, int format, const uint8_t* bits,
                             size_t bytes, uint32_t flags);
    // The next draw has what was uploaded to the texture (TextureSystem::finishUploads).
    void finishUploads(ITexture* texture);
    // Null when a texture of another kind has the name. When redefinesTexture, only with the render thread idle and the material load
    // jobs paused, as for applyReplacements.
    ITexture* createRenderTarget(const char* name, const char* group, const RenderTargetRequest& request);
    bool redefinesTexture(const char* name, const RenderTargetRequest& request) const;
    // What empties a render target when the game downloads it (TextureSystem::setTargetClear).
    void setTargetClear(std::function<void(ITexture*)> clear);
    // The back buffer changed size: render targets that follow it are made again.
    void onBackBufferResized(int width, int height);
    // A new texture detail: the loaded textures it changes are read again in the background (TextureSystem::setPicmip).
    void setPicmip(int picmip);
    // The game's Filtering Mode, with the render thread idle (StreamingTextureServices::setFiltering).
    void setFiltering(bool trilinear, int anisotropicLevel);
    // True when the textures read again for a new picmip are all ready to take their place.
    bool replacementsReady() const;
    // Puts them in place. Only with the render thread idle and the material load jobs paused (MaterialLoader::pause): both read
    // the textures' properties.
    void applyReplacements();
    // Number of file textures the library finished loading, including the ones that failed.
    size_t textureCount() const;
    // Waits until every started load has been uploaded and published; false on timeout.
    bool settle(uint32_t timeoutMs);
    // Starts a new frame of streaming and applies finished uploads.
    void beginFrame();
    // The shader API handles of the textures nobody holds are given back. With the render thread idle.
    void releaseUnusedHandles();
    // releaseUnusedHandles, and those textures are removed, as stock destroys them when it has unloaded materials
    // (TextureSystem::removeUnused): the next load of such a name reads its file. With the render thread idle.
    void removeUnused();
    // The game mounted or unmounted content: a name may give another file now (TextureSystem::noteMount).
    void noteMount();
    // Reads the loaded file textures whose name `wanted` picks again from their files (TextureSystem::reread). The number picked.
    size_t reread(const std::function<bool(const std::string& name)>& wanted);
    // True once after a texture was removed that still has shader API handles; releaseRemovedHandles then gives them back, on the
    // thread that binds (TextureSystem::takeHandlesToRelease).
    bool takeHandlesToRelease();
    void releaseRemovedHandles();
    // For a renderer that calls submitCollectedUploads before it hands recorded commands to the executor, and has the executor
    // call awaitCollectedUploads before it runs them when that said true: the small updates of a texture wait for that call and
    // go to the GPU together (TextureSystem::collectSubmissions). Once, before the first upload.
    void collectUploadSubmissions();
    bool submitCollectedUploads();
    void awaitCollectedUploads();

    // The average colour of a file texture's smallest mip, as stored (0..1, sRGB-encoded for colour textures),
    // read straight from the file. False when the file is missing or cannot be decoded.
    bool averageColour(const char* name, float rgba[4]) const;
    // Whether a loaded texture failed to load (it draws as the error stand-in).
    bool failed(const char* name) const;

    uint64_t imports() const;
    uint64_t retargets() const;

    struct Impl;

private:
    static std::unique_ptr<TextureStack> start(std::unique_ptr<Impl> impl);
    explicit TextureStack(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}   // namespace g64ms
