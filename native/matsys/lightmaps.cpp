#include "lightmaps.h"

#include <algorithm>
#include <cstring>

#include "bitmap/imageformat.h"

namespace g64ms {

namespace {

ImageFormat imageFormatOf(LightmapFormat format) {
    return format == LightmapFormat::Ldr ? IMAGE_FORMAT_RGBA8888 : format == LightmapFormat::HdrInteger ? IMAGE_FORMAT_RGBA16161616 : IMAGE_FORMAT_RGBA16161616F;
}

}   // namespace

LightmapPages::~LightmapPages() {
    releaseAll();
}

void LightmapPages::releaseAll() {
    for (const Page& page : pages_) api_.DeleteTexture(page.texture);
    pages_.clear();
    white_ = kInvalidPage;
    for (int& page : current_) page = kInvalidPage;
}

void LightmapPages::pageSize(int page, int& width, int& height) const {
    width = page >= 0 && page < pageCount() ? pages_[static_cast<size_t>(page)].width : width_;
    height = page >= 0 && page < pageCount() ? pages_[static_cast<size_t>(page)].height : height_;
}

void LightmapPages::setPageSize(int width, int height) {
    width_ = (std::max)(width, 1);
    height_ = (std::max)(height, 1);
}

int LightmapPages::allocatePage() { return allocatePage(width_, height_); }

int LightmapPages::allocatePage(int width, int height) {
    const intptr_t handle = api_.CreateTexture(width, height, 1, imageFormatOf(format_), 1, 1, 0, "lightmap page", "Lightmaps");
    if (!handle) return kInvalidPage;
    pages_.push_back({handle, width, height});
    return static_cast<int>(pages_.size()) - 1;
}

int LightmapPages::whitePage() {
    if (white_ != kInvalidPage) return white_;
    const int page = allocatePage();
    if (page == kInvalidPage) return page;
    // Every LDR byte full; with HDR pages a light value of 1.
    const size_t texelBytes = LightmapTexelBytes(format_);
    std::vector<uint8_t> white(static_cast<size_t>(width_) * height_ * texelBytes, 0xFF);
    if (format_ != LightmapFormat::Ldr) {
        const float fullBrightness[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        encoder_.encode(format_, fullBrightness, white.data());
    }
    for (size_t texel = 1; texel < static_cast<size_t>(width_) * height_; ++texel) std::memcpy(white.data() + texel * texelBytes, white.data(), texelBytes);
    if (!updateRect(page, 0, 0, width_, height_, white.data(), 0)) return kInvalidPage;
    white_ = page;
    return white_;
}

bool LightmapPages::contains(int page, int x, int y, int width, int height) const {
    int pageWidth = 0, pageHeight = 0;
    pageSize(page, pageWidth, pageHeight);
    return handle(page) && x >= 0 && y >= 0 && width > 0 && height > 0 && x + width <= pageWidth && y + height <= pageHeight;
}

bool LightmapPages::updateRect(int page, int x, int y, int width, int height, const uint8_t* rgba, size_t rowBytes) {
    if (!contains(page, x, y, width, height)) return false;
    const TextureWriteScope scope(api_);
    api_.ModifyTexture(handle(page));
    api_.TexSubImage2D(0, 0, x, y, 0, width, height, imageFormatOf(format_), static_cast<int>(rowBytes), false, const_cast<uint8_t*>(rgba));
    return true;
}

void LightmapPages::writeBlocks(IShaderAPI& api, LightmapFormat format, const Block* blocks, size_t count) {
    const TextureWriteScope scope(api);   // once for all of them
    for (size_t i = 0; i < count; ++i) {
        const Block& block = blocks[i];
        if (i == 0 || blocks[i - 1].texture != block.texture) api.ModifyTexture(block.texture);
        api.TexSubImage2D(0, 0, block.x, block.y, 0, block.width, block.height, imageFormatOf(format), 0, false, const_cast<uint8_t*>(block.texels));
    }
}

intptr_t LightmapPages::handle(int page) const {
    return page >= 0 && page < pageCount() ? pages_[static_cast<size_t>(page)].texture : 0;
}

}   // namespace g64ms
