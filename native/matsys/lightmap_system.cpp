#include "lightmap_system.h"

#include <algorithm>
#include <cmath>

#include "diag.h"
#include "gmod/imaterial.h"

namespace g64ms {

namespace {

IMaterialInternal* materialOf(const void* material) {
    return static_cast<IMaterialInternal*>(static_cast<IMaterial*>(const_cast<void*>(material)));
}

}   // namespace

LightmapSystem::LightmapSystem(LightmapPages& pages, const IMaterialSystemHardwareConfig& hardware)
    : pages_(pages),
      hardware_(hardware),
      layout_(*this, hardware.MaxTextureWidth(), hardware.MaxTextureHeight(), hardware.MaxTextureAspectRatio()) {}

void LightmapSystem::pageRange(const void* material, int firstPage, int lastPage) {
    materialOf(material)->SetMinLightmapPageID(firstPage);
    materialOf(material)->SetMaxLightmapPageID(lastPage);
}

void LightmapSystem::usesWhiteLightmap(const void* material) {
    if (material) materialOf(material)->SetNeedsWhiteLightmap(true);
}

void LightmapSystem::warn(const char* message, int width, int height) { Warn("LightmapSystem: %s (%d x %d)\n", message, width, height); }

void LightmapSystem::beginAllocation() {
    pages_.releaseAll();
    layout_.begin();
    batch_.reset();
    firstUpdate_ = true;
}

int LightmapSystem::allocate(int width, int height, int offset[2], IMaterial* material) {
    const int sortId = layout_.allocate(width, height, offset, material);
    if (static_cast<size_t>(sortId) < layout_.sortInfo().size()) {
        const int page = layout_.sortInfo()[static_cast<size_t>(sortId)].lightmapPage;
        if (page >= 0) batch_.addAllocated(page, static_cast<size_t>(width) * height);
    }
    return sortId;
}
int LightmapSystem::allocateWhite(IMaterial* material) { return layout_.allocateWhite(material); }

void LightmapSystem::endAllocation() {
    // stock 0x28DB0: RGBA8888 without HDR, RGBA16161616 with integer HDR, RGBA16161616F with float HDR
    const HDRType_t hdr = hardware_.GetHDRType();
    pages_.setFormat(hdr == HDR_TYPE_FLOAT ? LightmapFormat::HdrFloat : hdr == HDR_TYPE_INTEGER ? LightmapFormat::HdrInteger : LightmapFormat::Ldr);
    layout_.end();
    for (int page = 0; page <= layout_.pageCount(); ++page) {   // the map's pages, then the dynamic page
        int width = 0, height = 0;
        layout_.pageSize(page, width, height);
        pages_.allocatePage(width, height);
    }
}

int LightmapSystem::allocateDynamic(int size[2], int offset[2], int frameId) { return layout_.allocateDynamic(size, offset, frameId); }

void LightmapSystem::sortInfo(void* info) const {
    struct Entry {
        void* material;
        int page;
    };
    auto* entries = static_cast<Entry*>(info);
    const std::vector<LightmapSortInfo>& sorted = layout_.sortInfo();
    for (int id = 0; id < layout_.sortIdCount(); ++id) {
        const bool known = id < static_cast<int>(sorted.size());
        entries[id].material = known ? const_cast<void*>(sorted[static_cast<size_t>(id)].material) : nullptr;
        entries[id].page = known ? sorted[static_cast<size_t>(id)].lightmapPage : 0;
    }
}

bool LightmapSystem::update(int page, const int size[2], const int offset[2], const float* image, const float* bump1, const float* bump2, const float* bump3) {
    const int width = size[0], height = size[1];
    if (width <= 0 || height <= 0 || !image) return false;
    const bool bumped = bump1 && bump2 && bump3;
    const int images = bumped ? 4 : 1;
    const LightmapFormat format = pages_.format();
    const LightmapEncoder& encoder = pages_.encoder();
    const size_t texelBytes = LightmapTexelBytes(format);
    const size_t rowBytes = static_cast<size_t>(width) * images * texelBytes;
    ++updates_;
    if (batch_.isOpen()) {
        const LightmapBatch::Rect rect{offset[0], offset[1], width * images, height};
        if (!pages_.contains(page, rect.x, rect.y, rect.width, rect.height)) return false;
        int pageWidth = 0, pageHeight = 0;
        pages_.pageSize(page, pageWidth, pageHeight);
        uint8_t* texels = batch_.add(page, rect, pageWidth, pageHeight, texelBytes, writer());
        encoder.encodeBlock(format, width, height, image, bump1, bump2, bump3, texels, rowBytes);
        return true;
    }
    std::vector<uint8_t> block(rowBytes * height);
    encoder.encodeBlock(format, width, height, image, bump1, bump2, bump3, block.data(), rowBytes);
    if (!pages_.updateRect(page, offset[0], offset[1], width * images, height, block.data(), rowBytes)) return false;
    batch_.noteWritten(page);
    return true;
}

void LightmapSystem::beginUpdate() {
    batch_.begin();
    if (firstUpdate_) batchBegan_ = std::chrono::steady_clock::now();
}

void LightmapSystem::endUpdate() {
    batch_.end(writer());
    if (!firstUpdate_ || batch_.counts().blocks == 0) return;
    firstUpdate_ = false;
    const std::chrono::duration<double, std::milli> spent = std::chrono::steady_clock::now() - batchBegan_;
    Note("lightmaps: %d blocks of a new map written in %.0f ms (the engine's part included): %d whole pages, %d blocks on their own",
         batch_.counts().blocks, spent.count(), batch_.counts().wholePages, batch_.counts().singleBlocks);
}

}   // namespace g64ms
