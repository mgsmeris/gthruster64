#include "lightmap_system.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "diag.h"
#include "gmod/imaterial.h"
#include "render_queue.h"

namespace g64ms {

namespace {

// More than this in one batch is all the map's light again (a video mode change): whole pages, not blocks in a frame's memory.
constexpr size_t kMostRecordedBytes = 8 * 1024 * 1024;

struct WriteCommand {
    IShaderAPI* api;
    const LightmapPages::Block* blocks;
    size_t count;
    LightmapFormat format;
};
void runWrite(void*, const void* payload) {
    const auto* command = static_cast<const WriteCommand*>(payload);
    LightmapPages::writeBlocks(*command->api, command->format, command->blocks, command->count);
}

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

bool LightmapSystem::records() const { return queue_ && queue_->onRecorder() && !queue_->onExecutor(); }

void LightmapSystem::finishRecordedFrames() {
    if (records()) queue_->drain();
}

void LightmapSystem::recordWaiting() {
    if (waiting_.empty()) return;
    FrameBuffer& buffer = queue_->recording();
    auto* texels = static_cast<uint8_t*>(buffer.allocateData(waitingTexels_.size()));
    std::memcpy(texels, waitingTexels_.data(), waitingTexels_.size());
    auto* blocks = static_cast<LightmapPages::Block*>(buffer.allocateData(waiting_.size() * sizeof(LightmapPages::Block)));
    for (size_t i = 0; i < waiting_.size(); ++i) {
        const auto& [page, rect, start] = waiting_[i];
        blocks[i] = {pages_.handle(page), rect.x, rect.y, rect.width, rect.height, texels + start};
        batch_.noteWritten(page);
    }
    *buffer.append<WriteCommand>(&runWrite) = {&pages_.api(), blocks, waiting_.size(), pages_.format()};
    waiting_.clear();
    waitingTexels_.clear();
}

void LightmapSystem::writeWaitingNow() {
    finishRecordedFrames();
    writesNow_ = true;
    const size_t texelBytes = LightmapTexelBytes(pages_.format());
    for (const auto& [page, rect, start] : waiting_) {
        int pageWidth = 0, pageHeight = 0;
        pages_.pageSize(page, pageWidth, pageHeight);
        std::memcpy(batch_.add(page, rect, pageWidth, pageHeight, texelBytes, writer()), waitingTexels_.data() + start,
                    static_cast<size_t>(rect.width) * rect.height * texelBytes);
    }
    waiting_.clear();
    waitingTexels_.clear();
}

void LightmapSystem::beginAllocation() {
    finishRecordedFrames();
    pages_.releaseAll();
    layout_.begin();
    batch_.reset();
    waiting_.clear();
    waitingTexels_.clear();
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
    finishRecordedFrames();
    // stock 0x28DB0: RGBA8888 without HDR, RGBA16161616 with integer HDR, RGBA16161616F with float HDR
    const HDRType_t hdr = hardware_.GetHDRType();
    pages_.setFormat(hdr == HDR_TYPE_FLOAT ? LightmapFormat::HdrFloat : hdr == HDR_TYPE_INTEGER ? LightmapFormat::HdrInteger : LightmapFormat::Ldr);
    layout_.end();
    for (int page = 0; page <= layout_.pageCount(); ++page) {   // the map's pages, then the dynamic page
        int width = 0, height = 0;
        layout_.pageSize(page, width, height);
        pages_.allocatePage(width, height);
    }
    pages_.whitePage();   // made here, so that no draw on another thread adds a page while a map runs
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
    const LightmapBatch::Rect rect{offset[0], offset[1], width * images, height};
    if (records() && !(batch_.isOpen() && writesNow_)) {
        if (!pages_.contains(page, rect.x, rect.y, rect.width, rect.height)) return false;
        const size_t start = waitingTexels_.size();
        waitingTexels_.resize(start + rowBytes * height);
        waiting_.push_back({page, rect, start});
        encoder.encodeBlock(format, width, height, image, bump1, bump2, bump3, waitingTexels_.data() + start, rowBytes);
        if (!batch_.isOpen()) recordWaiting();
        else if (waitingTexels_.size() > kMostRecordedBytes) writeWaitingNow();
        return true;
    }
    if (batch_.isOpen()) {
        if (!pages_.contains(page, rect.x, rect.y, rect.width, rect.height)) return false;
        if (batch_.counts().blocks == 0) finishRecordedFrames();    // the first block of a new map; the engine also opens empty batches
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
    writesNow_ = firstUpdate_;
    if (firstUpdate_) batchBegan_ = std::chrono::steady_clock::now();
}

void LightmapSystem::endUpdate() {
    recordWaiting();
    writesNow_ = false;
    batch_.end(writer());
    if (!firstUpdate_ || batch_.counts().blocks == 0) return;
    firstUpdate_ = false;
    const std::chrono::duration<double, std::milli> spent = std::chrono::steady_clock::now() - batchBegan_;
    Note("lightmaps: %d blocks of a new map written in %.0f ms (the engine's part included): %d whole pages, %d blocks on their own",
         batch_.counts().blocks, spent.count(), batch_.counts().wholePages, batch_.counts().singleBlocks);
}

}   // namespace g64ms
