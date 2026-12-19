#include "lightmap_layout.h"

#include <algorithm>

namespace g64ms {

namespace {

int roundUpToPowerOfTwo(int value) {
    int result = 1;
    while (result < value) result <<= 1;
    return result;
}

}   // namespace

void LightmapLayout::newSortId(const void* material, int page) {
    ++sortIdCount_;
    sortInfo_.push_back({material, page});
}

void LightmapLayout::begin() {
    pageWidth_ = std::min(scale_ << 9, maxWidth_);
    pageHeight_ = std::min(scale_ << 8, maxHeight_);
    packers_.clear();
    packers_.emplace_back(pageWidth_, pageHeight_, 0);
    sortInfo_.clear();
    sortInfo_.push_back({nullptr, 0});   // sort id 0: the first page, before any material
    pageSizes_.clear();
    sortIdCount_ = 0;
    pageCount_ = 0;
    lastPage_ = 0;
    currentMaterial_ = nullptr;
    lastWhite_ = nullptr;
    whiteSeen_ = false;
}

int LightmapLayout::allocate(int width, int height, int offset[2], const void* material) {
    if (!material) {
        observer_.warn("lightmap block without a material", width, height);
        return sortIdCount_;
    }
    if (material != currentMaterial_) {
        // Only the page the previous material ended on stays open: earlier pages are full for what comes next.
        if (packers_.size() > 1) packers_.erase(packers_.begin(), packers_.end() - 1);
        if (currentMaterial_) {
            packers_.back().setSortId(packers_.back().sortId() + 1);
            newSortId(material, lastPage_);
        } else {
            sortInfo_[0].material = material;
        }
        currentMaterial_ = material;
        observer_.pageRange(material, lastPage_, lastPage_);
    }
    for (ImagePacker& packer : packers_)
        if (packer.addBlock(width, height, offset[0], offset[1])) return packer.sortId();

    ++lastPage_;
    newSortId(material, lastPage_);
    packers_.emplace_back(pageWidth_, pageHeight_, sortIdCount_);
    observer_.pageRange(material, lastPage_ - static_cast<int>(packers_.size()) + 1, lastPage_);
    if (packers_.back().addBlock(width, height, offset[0], offset[1])) return packers_.back().sortId();
    observer_.warn("lightmap block does not fit a page", width, height);
    return sortIdCount_;
}

int LightmapLayout::allocateWhite(const void* material) {
    if (material != lastWhite_ && (material || lastWhite_)) newSortId(material, kWhitePage);
    lastWhite_ = material;
    whiteSeen_ = true;
    observer_.usesWhiteLightmap(material);
    return sortIdCount_;
}

void LightmapLayout::end() {
    pageCount_ = lastPage_ + 1;
    ++sortIdCount_;
    pageSizes_.assign(static_cast<size_t>(pageCount_) + 1, {pageWidth_, pageHeight_});
    // The last page only needs the rows its blocks reach (a power of two), and is not flatter than the hardware allows
    // (stock 0x180041820: height = width / maxAspect when width / height exceeds it).
    const int usedHeight = packers_.empty() ? pageHeight_ : packers_.back().usedHeight();
    if (usedHeight > 0) {
        int height = roundUpToPowerOfTwo(usedHeight);
        if (maxAspect_ > 0 && pageWidth_ / height > maxAspect_) height = pageWidth_ / maxAspect_;
        pageSizes_[static_cast<size_t>(pageCount_) - 1].second = height;
    }
    dynamic_.reset(pageWidth_, pageHeight_, 0);
    dynamicFrame_ = -1;
    packers_.clear();
}

int LightmapLayout::allocateDynamic(const int size[2], int offset[2], int frameId) {
    if (frameId != dynamicFrame_) {
        dynamic_.reset(pageWidth_, pageHeight_, 0);
        dynamicFrame_ = frameId;
    }
    return dynamic_.addBlock(size[0], size[1], offset[0], offset[1]) ? dynamicPage() : -1;
}

void LightmapLayout::pageSize(int page, int& width, int& height) const {
    if (page < 0 && page >= kUserDefinedPage) {
        width = height = 1;
        return;
    }
    if (page < 0 || page >= static_cast<int>(pageSizes_.size())) {
        width = pageWidth_;
        height = pageHeight_;
        return;
    }
    width = pageSizes_[static_cast<size_t>(page)].first;
    height = pageSizes_[static_cast<size_t>(page)].second;
}

}   // namespace g64ms
