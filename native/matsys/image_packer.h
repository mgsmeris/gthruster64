// ImagePacker: the rectangle packer the stock material system puts lightmap blocks on a page with (CMatLightmaps's
// ImagePacker, read from materialsystem.dll). The page keeps, for each column, the lowest free row; a block goes to
// the column span whose highest column is lowest. Blocks leave the last two rows of the page free.
//
// The offsets it returns end up in the engine's surfaces, so the layout need not equal the stock one for the engine to
// work; it does, so that a map's lightmaps pack into the same number of pages as in the stock game.
#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

namespace g64ms {

class ImagePacker {
public:
    ImagePacker(int width, int height, int sortId) { reset(width, height, sortId); }

    void reset(int width, int height, int sortId) {
        width_ = width;
        height_ = height;
        sortId_ = sortId;
        wavefront_.assign(static_cast<size_t>(width), -1);
        usedArea_ = 0;
        usedHeight_ = 0;
        failWidth_ = width + 1;
        failHeight_ = height + 1;
    }

    // Places a block of `width` by `height` texels; false when the page has no room left for it.
    bool addBlock(int width, int height, int& x, int& y) {
        if (width >= failWidth_ && height >= failHeight_) return false;
        int bestX = -1;
        int lowest = height_;
        for (int outerX = 0; outerX <= width_ - width;) {
            int highest = wavefront_[static_cast<size_t>(outerX)];
            int highestIndex = outerX;
            for (int column = outerX; column < outerX + width; ++column)
                if (wavefront_[static_cast<size_t>(column)] >= highest) {
                    highest = wavefront_[static_cast<size_t>(column)];
                    highestIndex = column;
                }
            if (highest < lowest) {
                lowest = highest;
                bestX = outerX;
            }
            outerX = highestIndex + 1;
        }
        if (bestX < 0 || lowest + 1 + height >= height_ - 1) {
            failWidth_ = (std::min)(failWidth_, width);
            failHeight_ = (std::min)(failHeight_, height);
            return false;
        }
        x = bestX;
        y = lowest + 1;
        usedHeight_ = (std::max)(usedHeight_, y + height);
        std::fill_n(wavefront_.begin() + bestX, width, lowest + height);
        usedArea_ += static_cast<int64_t>(width) * height;
        return true;
    }

    int sortId() const { return sortId_; }
    void setSortId(int sortId) { sortId_ = sortId; }
    int width() const { return width_; }
    int height() const { return height_; }
    // The lowest row any block reaches (the height the page needs).
    int usedHeight() const { return usedHeight_; }
    int64_t usedArea() const { return usedArea_; }

private:
    int width_ = 0, height_ = 0, sortId_ = 0;
    std::vector<int> wavefront_;
    int64_t usedArea_ = 0;
    int usedHeight_ = 0;
    int failWidth_ = 0, failHeight_ = 0;
};

}   // namespace g64ms
