#include "lightmaps.h"

#include <algorithm>
#include <cstring>

#include "bitmap/imageformat.h"

namespace g64ms {

LightmapPages::~LightmapPages() {
    for (intptr_t page : pages_) api_.DeleteTexture(page);
}

void LightmapPages::setPageSize(int width, int height) {
    width_ = (std::max)(width, 1);
    height_ = (std::max)(height, 1);
}

int LightmapPages::allocatePage() {
    const intptr_t handle = api_.CreateTexture(width_, height_, 1, IMAGE_FORMAT_RGBA8888, 1, 1, 0, "lightmap page", "Lightmaps");
    if (!handle) return kInvalidPage;
    pages_.push_back(handle);
    return static_cast<int>(pages_.size()) - 1;
}

int LightmapPages::whitePage() {
    if (white_ != kInvalidPage) return white_;
    const int page = allocatePage();
    if (page == kInvalidPage) return page;
    const std::vector<uint8_t> white(static_cast<size_t>(width_) * height_ * 4, 0xFF);
    if (!updateRect(page, 0, 0, width_, height_, white.data(), 0)) return kInvalidPage;
    white_ = page;
    return white_;
}

bool LightmapPages::updateRect(int page, int x, int y, int width, int height, const uint8_t* rgba, size_t rowBytes) {
    const intptr_t texture = handle(page);
    if (!texture || x < 0 || y < 0 || width <= 0 || height <= 0 || x + width > width_ || y + height > height_) return false;
    api_.ModifyTexture(texture);
    api_.TexSubImage2D(0, 0, x, y, 0, width, height, IMAGE_FORMAT_RGBA8888, static_cast<int>(rowBytes), false, const_cast<uint8_t*>(rgba));
    return true;
}

intptr_t LightmapPages::handle(int page) const {
    return page >= 0 && page < pageCount() ? pages_[static_cast<size_t>(page)] : 0;
}

}   // namespace g64ms
