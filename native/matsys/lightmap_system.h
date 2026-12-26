// LightmapSystem: the lightmap half of IMaterialSystem as the engine drives it while it loads a map (the slots 88-96,
// 100-101 and 112 of GMod's IMaterialSystem vtable: BeginLightmapAllocation, EndLightmapAllocation, AllocateLightmap,
// AllocateWhiteLightmap, UpdateLightmap, GetNumSortIDs, GetSortInfo, GetLightmapPageSize, ResetMaterialLightmapPageInfo,
// BeginUpdateLightmaps, EndUpdateLightmaps and AllocateDynamicLightmap). MaterialSystem forwards those slots here.
//
// The placement rules are LightmapLayout's. The pages are RGBA8888, RGBA16161616 or RGBA16161616F, by the HDR type, and the
// conversion of the float texels is stock's (lightmap_convert.h).
#pragma once
#include <chrono>
#include <vector>

#include "materialsystem/imaterialsystemhardwareconfig.h"

#include "lightmap_batch.h"
#include "lightmap_layout.h"
#include "lightmaps.h"

namespace g64ms {

class IMaterial;
class RenderQueue;

class LightmapSystem final : private LightmapObserver {
public:
    // The hardware configuration gives the largest texture, its aspect limit and the HDR type the pages are made for.
    LightmapSystem(LightmapPages& pages, const IMaterialSystemHardwareConfig& hardware);

    // With a queue the render thread writes the blocks, in the frame's order: a light shows from the draws recorded after it on, and the
    // game thread does not wait for the shader API. Null writes at once, as before the first call.
    void setQueue(RenderQueue* queue) { queue_ = queue; }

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

    // With a queue the blocks between these go to the render thread as one command, in the order they came. The first blocks of a new
    // map, a batch over 8 MB and every batch without a queue are written at once, page by page (lightmap_batch.h).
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
    // A block for the render thread, converted, its texels from `start` on in waitingTexels_.
    struct WaitingBlock {
        int page;
        LightmapBatch::Rect rect;
        size_t start;
    };
    bool records() const;            // the calling thread is the one that records frames
    void finishRecordedFrames();     // before the pages change or are written at once
    void recordWaiting();
    void writeWaitingNow();
    void pageRange(const void* material, int firstPage, int lastPage) override;
    void usesWhiteLightmap(const void* material) override;
    void warn(const char* message, int width, int height) override;

    LightmapPages& pages_;
    const IMaterialSystemHardwareConfig& hardware_;
    LightmapLayout layout_;
    int updates_ = 0;
    LightmapBatch batch_;
    RenderQueue* queue_ = nullptr;
    std::vector<WaitingBlock> waiting_;
    std::vector<uint8_t> waitingTexels_;
    bool writesNow_ = false;                          // the open batch is written at once: new pages, or very many blocks
    bool firstUpdate_ = false;                        // the next batch is the first of new pages: it is logged
    std::chrono::steady_clock::time_point batchBegan_;
};

}   // namespace g64ms
