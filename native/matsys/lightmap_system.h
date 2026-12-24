// LightmapSystem: the lightmap half of IMaterialSystem as the engine drives it while it loads a map (the slots 88-96,
// 100-101 and 112 of GMod's IMaterialSystem vtable: BeginLightmapAllocation, EndLightmapAllocation, AllocateLightmap,
// AllocateWhiteLightmap, UpdateLightmap, GetNumSortIDs, GetSortInfo, GetLightmapPageSize, ResetMaterialLightmapPageInfo,
// BeginUpdateLightmaps, EndUpdateLightmaps and AllocateDynamicLightmap). The front IMaterialSystem object of the
// replacement material system will forward those slots here; until it exists the class is used on its own, as
// system_tail.h's classes are.
//
// The placement rules are LightmapLayout's. UpdateLightmap writes LDR RGBA8888 pages. The stock system also keeps HDR
// pages (RGBA16161616F, chosen by the HDR level); those need a page format LightmapPages does not offer yet.
// The LDR conversion of the float texels is plain: the colour is clamped by its largest channel and gamma-encoded.
// It is not the stock conversion table, so a lit map is close to the stock look but not identical.
#pragma once
#include <chrono>
#include <vector>

#include "materialsystem/imaterialsystemhardwareconfig.h"

#include "lightmap_batch.h"
#include "lightmap_layout.h"
#include "lightmaps.h"

namespace g64ms {

class IMaterial;

class LightmapSystem final : private LightmapObserver {
public:
    // The hardware configuration gives the largest texture, its aspect limit and the HDR type the pages are made for.
    LightmapSystem(LightmapPages& pages, const IMaterialSystemHardwareConfig& hardware);

    // IMaterialSystem::SetFlag's byte: the page size scale.
    void setPageScale(int scale) { layout_.setScale(scale); }

    void beginAllocation();
    int allocate(int width, int height, int offset[2], IMaterial* material);
    int allocateWhite(IMaterial* material);
    // Makes the pages of the map and the dynamic page.
    void endAllocation();
    int allocateDynamic(int size[2], int offset[2], int frameId);

    int sortIdCount() const { return layout_.sortIdCount(); }
    // `info` receives sortIdCount() entries: the material of each sort id and its page (negative: the white lightmap).
    void sortInfo(void* info) const;
    void pageSize(int page, int& width, int& height) const { layout_.pageSize(page, width, height); }
    int pageCount() const { return layout_.pageCount(); }
    // The page index the game binds for the dynamic lightmap.
    int dynamicPage() const { return layout_.dynamicPage(); }

    // Writes a block of float RGBA texels (4 floats each) into a page: `size` texels at `offset`. With the three bump
    // images the block is four images side by side (base, then the three bump directions), each `size[0]` wide, as the
    // engine allocated it; the bump images are scaled by the ratio of the base to their average, as the stock system does.
    bool update(int page, const int size[2], const int offset[2], const float* image, const float* bump1, const float* bump2, const float* bump3);

    // Between these the blocks are collected and written page by page (lightmap_batch.h).
    void beginUpdate();
    void endUpdate();

    int updateCount() const { return updates_; }

private:
    // Takes what a batch hands on to the page's texture.
    auto writer() {
        return [this](int page, int x, int y, int width, int height, const uint8_t* texels, size_t rowBytes) {
            pages_.updateRect(page, x, y, width, height, texels, rowBytes);
        };
    }
    void pageRange(const void* material, int firstPage, int lastPage) override;
    void usesWhiteLightmap(const void* material) override;
    void warn(const char* message, int width, int height) override;

    LightmapPages& pages_;
    const IMaterialSystemHardwareConfig& hardware_;
    LightmapLayout layout_;
    int updates_ = 0;
    LightmapBatch batch_;
    bool firstUpdate_ = false;                        // the next batch is the first of new pages: it is logged
    std::chrono::steady_clock::time_point batchBegan_;
};

}   // namespace g64ms
