// LightmapLayout: which page of the map's lightmaps each surface block lands on, and the sort ids the engine batches its
// surfaces by (the allocation half of the stock CMatLightmaps; IMaterialSystem slots BeginLightmapAllocation,
// AllocateLightmap, AllocateWhiteLightmap, EndLightmapAllocation, GetNumSortIDs, GetSortInfo, GetLightmapPageSize and
// AllocateDynamicLightmap). The rules are the ones read from materialsystem.dll (docs/materialsystem-rewrite.md
// section 12.4):
//  - a page is `scale << 9` by `scale << 8` texels, limited by the hardware's largest texture; `scale` is the byte
//    GMod's IMaterialSystem exposes as SetFlag (1 at start);
//  - blocks are allocated in the order the engine asks, one material after another; a material starts on the page the
//    previous one left off, and every change of material starts a new sort id;
//  - a block that fits no page of the material's current run starts a new page;
//  - the page the engine draws dynamic lightmaps (flashlight-lit surfaces) into follows the last map page.
// The layout holds no GPU object: LightmapSystem makes the pages when the allocation ends.
#pragma once
#include <cstdint>
#include <vector>

#include "image_packer.h"

namespace g64ms {

// What the layout reports about the materials it was given (opaque to it): the range of pages a material's blocks span,
// and that it asked for the white lightmap.
class LightmapObserver {
public:
    virtual ~LightmapObserver() = default;
    virtual void pageRange(const void* material, int firstPage, int lastPage) = 0;
    virtual void usesWhiteLightmap(const void* material) = 0;
    virtual void warn(const char* message, int width, int height) = 0;
};

struct LightmapSortInfo {
    const void* material;
    int lightmapPage;   // a page index, or kWhitePage
};

class LightmapLayout {
public:
    static constexpr int kWhitePage = -1;       // MATERIAL_SYSTEM_LIGHTMAP_PAGE_WHITE
    static constexpr int kWhiteBumpPage = -2;
    static constexpr int kUserDefinedPage = -3;

    // `maxTextureAspectRatio` is the hardware configuration's: the last page is never flatter than that.
    LightmapLayout(LightmapObserver& observer, int maxTextureWidth, int maxTextureHeight, int maxTextureAspectRatio)
        : observer_(observer), maxWidth_(maxTextureWidth), maxHeight_(maxTextureHeight), maxAspect_(maxTextureAspectRatio) {}

    // The page size scale (GMod's SetFlag byte); applies to the next allocation.
    void setScale(int scale) { scale_ = scale < 1 ? 1 : scale; }
    int scale() const { return scale_; }

    void begin();
    // Returns the sort id of the block; `offset` is the block's place on its page.
    int allocate(int width, int height, int offset[2], const void* material);
    int allocateWhite(const void* material);
    void end();

    // The dynamic page: a block valid for one frame; returns the page or -1.
    int allocateDynamic(const int size[2], int offset[2], int frameId);

    int sortIdCount() const { return sortIdCount_; }
    const std::vector<LightmapSortInfo>& sortInfo() const { return sortInfo_; }
    // Map pages, without the dynamic page.
    int pageCount() const { return pageCount_; }
    int dynamicPage() const { return pageCount_; }
    void pageSize(int page, int& width, int& height) const;

private:
    void newSortId(const void* material, int page);

    LightmapObserver& observer_;
    int maxWidth_, maxHeight_, maxAspect_;
    int scale_ = 1;
    int pageWidth_ = 512, pageHeight_ = 256;

    std::vector<ImagePacker> packers_;
    std::vector<LightmapSortInfo> sortInfo_;
    std::vector<std::pair<int, int>> pageSizes_;
    int sortIdCount_ = 0;
    int pageCount_ = 0;
    int lastPage_ = 0;
    const void* currentMaterial_ = nullptr;
    const void* lastWhite_ = nullptr;
    bool whiteSeen_ = false;
    ImagePacker dynamic_{1, 1, 0};
    int dynamicFrame_ = -1;
};

}   // namespace g64ms
