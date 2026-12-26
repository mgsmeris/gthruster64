// Lightmap pages: the textures the engine's surfaces share for baked lighting, and the page a lightmapped draw
// samples. A page is a shader API texture (RGBA8888, or 16 bits per channel with HDR: lightmap_convert.h); the engine writes
// rectangles into it as it packs surfaces
// (IMaterialSystem::UpdateLightmap), and IShaderUtil::BindStandardTexture binds the current page for the
// lightmap samplers of LightmappedGeneric and its relatives.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "shaderapi/ishaderapi.h"

#include "draw_run.h"
#include "lightmap_convert.h"

namespace g64ms {

// Holds the shader API while a texture is chosen and written: another thread's work must not change the choice in between.
class TextureWriteScope {
public:
    explicit TextureWriteScope(IShaderAPI& api) : api_(api) { api_.ShaderLock(); }
    ~TextureWriteScope() { api_.ShaderUnlock(); }
    TextureWriteScope(const TextureWriteScope&) = delete;
    TextureWriteScope& operator=(const TextureWriteScope&) = delete;

private:
    IShaderAPI& api_;
};

class LightmapPages {
public:
    static constexpr int kInvalidPage = -1;

    explicit LightmapPages(IShaderAPI& api) : api_(api) {}
    LightmapPages(const LightmapPages&) = delete;
    LightmapPages& operator=(const LightmapPages&) = delete;
    ~LightmapPages();

    // Page size for pages made from now on (the engine asks the same size for every page of a map).
    void setPageSize(int width, int height);
    int pageWidth() const { return width_; }
    int pageHeight() const { return height_; }

    // A new page, black. Returns its id, or kInvalidPage when the shader API cannot make the texture.
    int allocatePage();
    // A new page of its own size (the lightmap layout sizes the last page of a map to what it holds).
    int allocatePage(int width, int height);
    // Frees every page, the white one included (a new map).
    void releaseAll();
    void pageSize(int page, int& width, int& height) const;
    // The page of solid white that surfaces without a lightmap read.
    int whitePage();
    // The format of the pages made from now on and the table their texels are converted with.
    void setFormat(LightmapFormat format) { format_ = format; }
    LightmapFormat format() const { return format_; }
    void setMonitorGamma(float gamma) { encoder_ = LightmapEncoder(gamma); }
    const LightmapEncoder& encoder() const { return encoder_; }

    // Whether the page exists and the rectangle lies on it.
    bool contains(int page, int x, int y, int width, int height) const;
    // Writes a rectangle of texels in the page format (rows `rowBytes` apart; 0 for tightly packed) into a page.
    bool updateRect(int page, int x, int y, int width, int height, const uint8_t* rgba, size_t rowBytes);

    // A rectangle of tightly packed texels in the page format and the texture it goes to.
    struct Block {
        intptr_t texture;
        int x, y, width, height;
        const uint8_t* texels;
    };
    static void writeBlocks(IShaderAPI& api, LightmapFormat format, const Block* blocks, size_t count);
    IShaderAPI& api() const { return api_; }

    // The page bound for the draws of the calling thread: each thread of a parallel run (draw_run.h) binds its own.
    void setCurrentPage(int page) { current_[drawSlot()] = page; }
    int currentPage() const { return current_[drawSlot()]; }
    void copyCurrentPage(int fromSlot, int toSlot) { current_[toSlot] = current_[fromSlot]; }
    // The shader API handle of a page; 0 for an id that does not exist.
    intptr_t handle(int page) const;
    int pageCount() const { return static_cast<int>(pages_.size()); }

private:
    IShaderAPI& api_;
    int width_ = 256;
    int height_ = 256;
    static_assert(kDrawSlots == 5, "one initial page per draw slot");
    int current_[kDrawSlots] = {kInvalidPage, kInvalidPage, kInvalidPage, kInvalidPage, kInvalidPage};
    int white_ = kInvalidPage;
    LightmapFormat format_ = LightmapFormat::Ldr;
    LightmapEncoder encoder_;
    struct Page {
        intptr_t texture;
        int width, height;
    };
    std::vector<Page> pages_;
};

}   // namespace g64ms
