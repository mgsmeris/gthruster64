// LightmapBatch: the blocks the engine writes between BeginUpdateLightmaps and EndUpdateLightmaps, joined into one texture
// write per page where a page is written completely.
//
// After a map load the engine writes every surface's block once, sorted by page (engine.dll E5AA0). As a texture write of its
// own each block cost a copy command and upload memory rounded up to 256 bytes per row and 512 per block, and the first block
// of a page also a write of zeros to all of it: over 512 MB on rp_paralake_city_v6. A batch keeps the blocks of one page at
// a time and hands them on when the next page begins or the batch ends:
//  - as one write of the whole page, when the page was never written (the rest of it is black, as a new page is) or when the
//    batch holds every block allocated on it (what lies between the blocks is never sampled);
//  - else block by block, as they came.
// No GPU object in here: the owner passes `write(page, x, y, width, height, texels, rowBytes)`.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace g64ms {

class LightmapBatch {
public:
    struct Rect {
        int x, y, width, height;
    };
    // What the batches since the last reset wrote.
    struct Counts {
        int blocks = 0, wholePages = 0, singleBlocks = 0;
    };

    // New pages follow: forgets the open batch and what the old pages held.
    void reset() {
        pages_.clear();
        dropPending();
        open_ = false;
        counts_ = {};
    }
    // The engine reserved a block of this many texels on `page`.
    void addAllocated(int page, size_t texels) { state(page).allocated += texels; }

    // A block went to `page` outside a batch: what the page holds has to stay.
    void noteWritten(int page) { state(page).written = true; }

    void begin() { open_ = true; }
    bool isOpen() const { return open_; }

    // Memory for the texels of a block, rows tightly packed; valid until the next call. The caller fills it.
    template <class Write>
    uint8_t* add(int page, const Rect& rect, int pageWidth, int pageHeight, size_t texelBytes, Write&& write) {
        if (page != page_) handOn(write);
        page_ = page;
        pageWidth_ = pageWidth;
        pageHeight_ = pageHeight;
        texelBytes_ = texelBytes;
        const size_t start = texels_.size();
        texels_.resize(start + bytesOf(rect));
        blocks_.push_back({rect, start});
        ++counts_.blocks;
        return texels_.data() + start;
    }

    template <class Write>
    void end(Write&& write) {
        handOn(write);
        open_ = false;
    }

    const Counts& counts() const { return counts_; }

private:
    struct PageState {
        size_t allocated = 0;    // texels of the engine's blocks on it
        bool written = false;
    };
    struct Block {
        Rect rect;
        size_t start;            // in texels_
    };

    PageState& state(int page) {
        if (static_cast<size_t>(page) >= pages_.size()) pages_.resize(static_cast<size_t>(page) + 1);
        return pages_[static_cast<size_t>(page)];
    }
    size_t bytesOf(const Rect& rect) const { return static_cast<size_t>(rect.width) * rect.height * texelBytes_; }
    void dropPending() {
        blocks_.clear();
        texels_.clear();
        page_ = kNoPage;
    }

    // Whether the blocks are all of the page's: as many texels as were allocated, and no block twice.
    bool holdsEveryBlock(const PageState& page) const {
        size_t texels = 0;
        for (const Block& block : blocks_) texels += static_cast<size_t>(block.rect.width) * block.rect.height;
        if (page.allocated == 0 || texels != page.allocated) return false;
        std::vector<std::pair<int, int>> corners;
        corners.reserve(blocks_.size());
        for (const Block& block : blocks_) corners.emplace_back(block.rect.x, block.rect.y);
        std::sort(corners.begin(), corners.end());
        return std::adjacent_find(corners.begin(), corners.end()) == corners.end();
    }

    template <class Write>
    void handOn(Write&& write) {
        if (blocks_.empty()) return;
        PageState& page = state(page_);
        if (!page.written || holdsEveryBlock(page)) {
            const size_t pageRow = static_cast<size_t>(pageWidth_) * texelBytes_;
            whole_.assign(pageRow * pageHeight_, 0);
            for (const Block& block : blocks_) {
                const size_t row = static_cast<size_t>(block.rect.width) * texelBytes_;
                uint8_t* to = whole_.data() + block.rect.y * pageRow + block.rect.x * texelBytes_;
                for (int y = 0; y < block.rect.height; ++y) std::memcpy(to + y * pageRow, texels_.data() + block.start + y * row, row);
            }
            write(page_, 0, 0, pageWidth_, pageHeight_, whole_.data(), pageRow);
            ++counts_.wholePages;
        } else {
            for (const Block& block : blocks_)
                write(page_, block.rect.x, block.rect.y, block.rect.width, block.rect.height, texels_.data() + block.start,
                      static_cast<size_t>(block.rect.width) * texelBytes_);
            counts_.singleBlocks += static_cast<int>(blocks_.size());
        }
        page.written = true;
        dropPending();
    }

    static constexpr int kNoPage = -1;
    std::vector<PageState> pages_;
    std::vector<Block> blocks_;
    std::vector<uint8_t> texels_;    // the blocks' texels, one after another
    std::vector<uint8_t> whole_;
    int page_ = kNoPage;
    int pageWidth_ = 0, pageHeight_ = 0;
    size_t texelBytes_ = 0;
    bool open_ = false;
    Counts counts_;
};

}   // namespace g64ms
